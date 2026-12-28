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
static ModelCheck IsBike, IsBmx, IsQuad, IsBoat, IsCar, IsMonster, IsPlane, IsHeli, IsTrain;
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

// ключ зажигания, один и тот же на кнопке и на мини-значке
// s: 0 = заглушен (ключ повёрнут назад), 1 = заведён (повернулся на место)
static void KeyIcon(float x, float y, float r, float s, const CRGBA& c)
{
    float a = (-45.0f - 70.0f*(1.0f - s)) * 0.0174533f;
    float dx = cosf(a), dy = sinf(a), nx = -dy, ny = dx;   // вдоль ключа и поперёк
    auto Bar = [&](float u0, float u1, float v0, float v1)
    {
        Poly(x + r*(dx*u0 + nx*v1), y + r*(dy*u0 + ny*v1),  x + r*(dx*u1 + nx*v1), y + r*(dy*u1 + ny*v1),
             x + r*(dx*u0 + nx*v0), y + r*(dy*u0 + ny*v0),  x + r*(dx*u1 + nx*v0), y + r*(dy*u1 + ny*v0), c);
    };
    Arc(x + r*dx*0.20f, y + r*dy*0.20f, r*0.085f, r*0.19f, 0, 360, c);   // головка
    Bar(-0.38f, 0.04f, -0.052f, 0.052f);                                  // стержень
    Bar(-0.38f, -0.30f, 0.04f, 0.18f);                                    // зубцы
    Bar(-0.23f, -0.16f, 0.04f, 0.14f);
}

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

    x = cx + (hasLock ? 52.5f : 17.5f)*u;          // ключ
    KeyIcon(x, iy, 21.0f*u, e, ei);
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

// s: 0 = заглушен, 1 = заведён; ключ поворачивается и белеет
static void EngineIcon(float x, float y, float r, float s)
{
    const CRGBA off = {200, 12, 30, 255};
    CRGBA c = Mix(off, WHITE, s, 1.0f);
    KeyIcon(x, y, r, s, c);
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

// глушение мотора: конец записи Honda, 22050 Гц, моно
static const int16_t STOP_SOUND[] = {
    0,5,0,6,9,16,34,-2,43,43,0,55,18,-17,9,20,
    -29,-9,-32,-62,-118,-72,69,37,32,4,-153,-126,-221,-228,-165,-112,
    -86,-24,33,-53,90,229,272,142,161,145,34,193,70,-29,84,38,
    -124,-309,-208,-236,-360,-124,53,-114,-69,95,91,117,-193,-356,-591,-730,
    -742,-382,191,-1,143,49,152,360,185,338,-30,262,456,195,391,298,
    610,231,138,279,155,-15,306,163,-59,-437,36,-106,-544,441,29,79,
    62,-579,-789,-313,-206,-149,125,556,995,901,344,58,354,128,-60,-73,
    -313,12,750,1046,840,372,-30,-467,-524,-11,189,124,295,542,-342,108,
    499,36,-153,-422,-516,-821,-529,466,340,-252,147,0,188,-30,-116,835,
    994,1343,1152,120,531,1120,201,361,1395,1117,1259,278,-162,-754,-369,-162,
    -1455,-776,712,1125,678,957,507,559,-477,-1059,-1060,-1983,-1202,-1253,-1368,-1542,
    -1207,-395,-541,-928,-799,-204,-116,681,1373,1037,786,-457,-837,462,-1209,-390,
    -162,-856,877,1554,1859,392,596,737,704,663,726,1226,1057,1131,-391,376,
    530,-45,-487,-1638,-401,-95,-153,753,124,909,725,-206,-1178,-1261,-1037,-1442,
    -692,-17,-209,-487,152,-346,330,1445,485,-838,42,238,364,1385,1027,-249,
    -592,196,-609,-473,1368,2231,2077,1683,2144,139,-1409,-711,-145,578,387,448,
    -92,310,264,-663,-25,436,1782,1819,1108,2705,1290,-1336,248,-1390,-1517,-300,
    -1302,-723,40,835,612,88,1751,417,-55,-147,-1486,-673,-792,-1156,-796,-904,
    -2263,-1394,-1025,-936,-195,-284,-957,-879,-775,-2012,-774,-980,-1080,1544,771,445,
    -505,1175,2701,1776,-16,-606,462,-2080,-1669,-3525,-2245,-1264,-1472,438,-1061,-767,
    -1519,117,282,-1091,-550,19,194,-102,510,-571,-1480,-299,-992,452,435,993,
    425,1685,1996,1552,1465,-1163,238,95,1367,2604,4701,4888,2398,3000,3679,2442,
    1482,534,-97,-169,-874,-626,-1595,-1019,-1875,-2383,-1069,-991,-1806,86,-748,-3079,
    -2314,-1311,-1140,-2671,-2539,-2665,-2044,-2650,-2568,-2553,-2543,-3751,-929,758,-601,-365,
    383,1361,996,1022,1723,659,179,-32,-311,857,3171,4392,3148,3400,3077,3209,
    3331,-982,-1520,-234,-795,-624,-908,-2769,-3566,-2556,-4188,-2305,-2853,-2180,-186,-1595,
    -713,-180,997,-16,186,-1205,129,-245,-1487,-354,161,1749,833,-101,-431,-701,
    -949,-3654,-5799,-6373,-4695,-2499,-2466,-1018,3556,5399,3633,4625,3729,2886,-1017,-578,
    -245,-1878,-1046,779,-1588,-1162,1170,194,-647,-1007,-1039,-666,670,174,-899,-157,
    -287,-2613,-1333,-2545,-3939,-1399,-3641,-3868,-3558,-2933,-1452,-1169,657,920,505,-70,
    231,1748,182,-1491,-889,-869,1609,1596,2357,2949,1254,829,-763,-738,-270,1053,
    669,2621,3219,-38,2023,1695,960,1158,950,-163,1212,1651,-582,1113,1129,131,
    1123,376,-1121,1310,2351,2435,-803,-2419,3276,797,1628,2104,307,1675,2832,5577,
    5031,5253,5481,3581,4725,2773,1712,1284,523,-1860,-2333,-4205,-2007,-4951,-8592,-5645,
    -3409,137,1305,2204,2325,4410,4747,4290,1797,3247,-1224,-2230,2067,2574,-3353,-2519,
    1704,-1030,-2514,-1447,-2304,-2208,-2603,-4408,797,31,-1700,-1753,-109,4244,3761,3581,
    2454,1705,2985,1431,3698,60,-1582,-719,1287,3865,1108,1287,-122,-820,-375,-1950,
    -740,250,1078,1908,-1722,-697,459,1212,809,1512,1947,2314,3020,2156,1950,1348,
    1083,1248,-1234,-2988,-4597,-2245,-360,-2461,-4489,-5288,-5635,-3302,-4185,-4348,712,864,
    -1666,-54,621,2874,151,-951,7468,8283,3825,2884,4592,2197,1914,1487,2308,-1303,
    -2625,-811,-2186,-1625,2955,1305,871,3235,1065,1046,-114,292,1759,490,398,-3720,
    -1809,-324,-3034,-3122,-5204,-1942,-2490,-2006,2381,3022,3235,658,-813,-1419,-3130,-1501,
    4130,1546,-2372,-5204,-2680,-1651,-4717,-2077,2815,4070,4315,4674,3889,2914,131,1356,
    -558,-1348,-2323,1591,516,1178,814,712,2377,-2453,-3088,-3522,-1335,-722,2278,6749,
    6076,4619,2949,635,-1145,-1053,-1144,-717,-2967,-1919,266,811,1888,-267,2145,-1277,
    -5973,-1273,-6322,-4091,-595,-743,-1206,-3759,-1708,-399,1561,4292,4359,-1611,2511,4163,
    3018,2303,1691,-664,-726,788,329,-1254,-6719,-4812,-6880,-5992,-3088,-4008,-2471,-399,
    -408,-491,3497,3340,3507,-875,-2173,-1481,-2958,-3071,-2707,-1824,-6108,-2407,-2948,-5850,
    -6506,-3373,-1190,-2600,-406,771,1854,1593,1519,1457,-759,-46,2775,51,-1423,-1700,
    12,-4704,-10891,-6071,21,-3063,-862,815,1858,3430,1306,2855,-1693,1866,1155,547,
    1285,-1695,-6033,-9986,-8270,-7587,-7747,-6195,48,2435,2744,5198,7778,5666,4459,2377,
    2353,1406,-6880,-3570,301,-1728,1081,1498,3320,2171,3147,6430,3836,2059,6112,6297,
    5378,5641,6946,6020,1072,1133,-2081,-2465,-2722,-5081,-4995,249,1767,-1542,1145,2350,
    590,-3752,-6329,-5725,-5821,-6047,-3544,-2034,-4238,-592,1152,1827,2527,-2322,-3379,-1064,
    -5168,-5336,-2815,684,1941,762,677,23,-487,-2704,-3541,-2269,-682,2341,7895,2597,
    6726,10125,3913,3294,-647,-2357,-874,-2483,-2043,545,-2130,521,4526,2830,4444,3420,
    3014,5304,1729,-2004,1169,2425,2222,2202,1782,1159,-3685,-7202,-8285,-4265,-4444,-1454,
    5695,6516,5763,3927,5927,4700,2661,3478,-1806,-3140,758,835,2908,3729,-951,-2647,
    1526,1231,5236,5637,3782,6811,898,4280,3396,-946,652,4434,1705,816,7130,4724,
    -1096,-3299,-1507,-5270,-3893,-5560,-1526,-521,-1690,2661,4352,946,2507,3140,5985,6826,
    -454,2739,-3473,-3323,-2294,-4990,-4434,-4893,-6038,-4000,792,763,2405,5975,5202,8169,
    4183,1101,57,-3671,-4869,-2666,1826,-3285,-3599,-724,-1043,1140,3323,1676,1961,3797,
    1265,2439,4884,3797,2937,-2285,-8164,-5908,-840,111,1560,3236,951,-1797,-1362,-2038,
    -893,2661,2415,2043,1410,-2425,-381,1256,-1734,-2256,-4743,-6908,-3328,-2801,570,-666,
    -4444,-251,772,-309,1657,4188,6314,6434,5222,5888,4164,1888,-1309,-2159,1565,1130,
    835,6971,3314,1541,4483,-1096,-574,1971,-3371,-53,-956,893,835,-3396,-1333,-3758,
    -4371,-7096,-5386,-154,-62,154,-260,-2903,-5024,1497,-429,-3086,-3531,-8676,-4352,-415,
    3850,-3024,-405,352,-4183,-5314,-6869,-3164,-3222,-4386,-4144,1913,5256,3521,-352,-1227,
    314,4241,5487,5908,5526,5574,7483,3705,3270,2328,1671,1705,714,1444,-3323,-1932,
    -4768,-10323,-10096,-10835,-7342,-7294,-5357,-72,2869,4241,647,-2449,1700,183,231,4038,
    2845,4333,2000,2173,-951,2599,6507,-681,449,193,-526,5304,4362,8700,10323,6159,
    8681,10367,9743,4173,3690,-932,874,323,-4932,-6821,-11507,-12463,-12681,-9637,-10589,-8458,
    -2169,-1555,719,4342,5937,333,2845,2743,-1502,-623,-3275,-4560,-4043,-3835,-3101,-1599,
    -2062,1550,3082,-599,130,1256,-24,2304,-2454,-5507,-1400,-2130,-2695,-4618,246,371,
    -5642,-3125,-632,67,-1115,-7130,-6574,1289,-1381,-2169,265,-3753,-2487,193,463,4768,
    169,2545,5719,956,-3685,-5318,-1971,2917,2067,318,2724,2792,-681,-3792,1512,3193,
    -1014,2241,5922,7830,3724,4826,5657,-2400,-3120,-2995,-922,164,-584,405,-1347,-3869,
    -2806,-2671,14,-1309,-2719,3512,3004,-3666,2695,5961,1816,2743,1681,-1193,-2120,-1816,
    -1280,-3033,922,3565,1299,1188,1859,-1053,-3004,-4927,-3811,-3188,-3729,-1028,-3285,-7173,
    -9400,-7183,-3033,-3425,-4729,-183,2647,1227,1362,4623,3874,1212,2821,1932,-681,188,
    888,2623,-2806,-599,-2009,-1975,3922,5000,7473,8444,8222,9657,6565,4154,5106,2386,
    -309,-1415,-2855,-3096,-1550,-4623,-4000,-5951,-3661,-1729,-5657,-1188,4816,589,-2193,859,
    1400,-1526,3159,7024,1521,1971,2966,2705,1425,-560,2256,188,4855,5685,3415,3734,
    2111,893,1874,3642,3661,3400,8265,6227,4067,7541,2512,-1101,-1009,1415,2289,2111,
    729,-3729,-8995,-8512,-5864,-7444,-9202,-7937,-6149,-1661,-1526,-1816,1845,1067,-1516,-1971,
    246,2028,1647,-3164,-4294,-1579,-647,1908,3328,4739,1429,1062,439,2396,5144,3342,
    2816,3024,-1507,826,1565,3227,-1714,-652,2821,7748,8193,6140,5033,1806,1570,-3478,
    -1198,-1342,-1328,-3917,-1739,-2497,-2516,-3632,-5864,-922,3289,444,-2458,-294,-1492,-3758,
    -4695,-1850,1937,-743,3019,227,-1318,855,-1391,-2400,927,2516,-497,3681,7299,5777,
    4086,5169,5917,8318,8067,1888,4787,1917,734,1874,1391,-739,-2285,-4830,-6975,-5367,
    -5748,-3888,-5801,-8777,-6710,550,1855,4362,4492,980,202,-1516,-227,-3376,-2869,-1990,
    -7285,-2792,-734,-3149,-2695,845,-2299,2164,7381,3729,3043,1033,1227,980,2154,5207,
    2570,1536,3642,2758,1449,4507,6376,2096,3207,4483,-1550,942,6285,3135,-2594,-632,
    -1971,-743,-4487,-1550,-859,-173,8091,2777,4724,6492,2251,2685,-2386,-6483,-2507,-1710,
    72,-4816,-946,-2434,-10062,-9913,-6202,-4309,-5792,-1188,-545,2700,3270,-1062,1855,4425,
    4763,3714,898,3014,3454,-48,-2748,-2743,-2159,-1135,3879,3714,-574,-1927,1000,1019,
    -1449,3690,579,-3019,-2227,-4975,-4956,-1463,-2589,-685,-1381,-7362,-3410,-5971,-5850,-5144,
    -3338,-3864,-6932,-3884,444,-6995,-3487,-816,-8468,-7821,-8207,-5811,-5657,-1391,-57,-2719,
    -227,1120,-584,386,6483,4483,231,1487,2111,-951,-1705,-1038,-4057,-4705,-3516,1584,
    3705,5753,7594,5850,2884,2536,-903,-2043,-1270,376,-2420,-3415,-53,-3111,-2439,-5067,
    -3323,1888,2396,-62,-2096,1729,2787,-1135,-1376,3652,2801,270,4487,1739,-270,-473,
    1927,1492,-1937,-4,-2555,-792,-3560,-1608,9212,6608,4130,4980,1492,4439,1164,-1468,
    -1541,-1294,-3207,-3309,-5333,-3434,-893,-10014,-9724,-4207,-4241,-1328,-2594,-458,473,-4792,
    -1681,-3173,-7434,-4072,-3270,-6391,-512,-2352,3801,4391,4135,6294,2821,5980,7618,7734,
    3357,468,-666,-787,-1753,-2811,-2739,154,1734,1318,3835,6768,2183,-202,4246,893,
    1884,4975,5009,429,507,188,2434,2700,-1120,-710,-2676,-1797,-3613,4618,3323,801,
    1227,-623,628,-3990,-1642,821,1231,4995,3845,2009,5149,4362,1048,642,-38,-1033,
    6594,7212,4536,3913,4922,7024,1405,-1362,-2811,-1502,855,-1400,439,-154,4487,1048,
    4096,10927,3507,8859,8434,11357,7724,-1212,768,-5618,-10425,-10053,-8478,-2294,-1405,-2169,
    -57,-2468,-6811,-4096,-3512,-5497,-5690,-4850,-7352,-3439,-5666,154,724,-6367,144,-3628,
    -1193,3289,1164,4048,1623,-3710,-5120,-4937,-4995,-2091,1212,1497,-719,-1231,3130,5946,
    227,-1898,454,1289,5579,4019,3507,3661,1294,821,1033,-1550,14,-82,599,-270,
    1202,7333,5217,4444,1956,1198,-864,-8400,-5096,-5782,-5797,-6710,-4772,-492,-463,164,
    125,4685,6231,3246,2541,-1719,1787,-1763,-3067,2062,1144,154,1661,4594,1318,1845,
    4792,5454,2768,3748,4502,2318,2053,2879,4637,3473,922,864,-816,-323,-77,2019,
    2444,3082,6695,2217,526,-1265,-2193,-2376,-2768,-6932,-4850,2357,-966,-3681,-1483,-347,
    -1415,3096,2772,5086,5657,2966,1198,565,-2207,884,-1096,318,-1879,-5106,-130,-7599,
    -8758,-5671,-4425,-4700,-3420,623,1265,2067,5468,5357,3937,5367,6275,8458,1647,589,
    739,-1115,-2333,-7164,-7536,-2903,-3188,-6154,-4096,-352,-5753,-8821,-1777,-3565,-2613,3251,
    4995,826,-2816,835,2449,-468,-937,-1067,-3352,-169,362,-4642,4,-1623,-1178,642,
    -2739,-864,2681,1439,5545,7149,4642,2879,4033,1463,362,-2125,-5879,-6956,-3975,-1396,
    -77,-7700,-6589,38,-526,2724,-67,3463,5555,3821,1594,-599,-1710,-2917,-1951,-2091,
    -2927,-7449,-6434,-5898,-4801,-5154,-3463,1415,-4391,-3193,-821,2062,2415,719,4004,3724,
    -400,-859,-2792,-975,-3091,-3816,-893,-864,4410,3855,4835,5946,2942,4526,3265,1473,
    3975,3526,-2077,-4159,-5724,-3188,-1946,-1816,1236,-3333,-2314,-995,-1294,4067,729,-285,
    3280,7096,5560,-942,-4164,-2753,-3164,-2603,-1541,-5932,-3019,-188,-4091,86,-1207,-1971,
    -33,5115,9342,9671,9217,7188,1420,1314,-1391,-3067,-3961,-6362,-3797,-4642,-4618,-3492,
    -2280,-4207,371,-1937,2048,2768,5062,4874,2700,7536,6115,1695,3869,-1236,-4676,-4748,
    -9657,-4565,-1671,-2574,-3922,-4096,-3917,-8038,-5333,-4289,-4922,-975,-2159,-3888,2425,1623,
    -2942,-2893,-787,33,1647,1830,1864,449,-637,2657,1260,1483,-1743,2318,6961,7280,
    4782,4700,4173,3140,159,429,1739,-714,309,1256,1246,2289,3304,2415,3913,2608,
    3009,2714,2275,-2594,-3594,2173,-806,-1927,-2657,-4367,-4376,-966,3840,2787,5473,5024,
    2579,4478,4502,835,-584,1743,1840,1830,-763,-2739,-91,-1352,-3594,-1241,1840,5352,
    6091,1309,1468,3483,826,1193,1376,3289,-463,-946,463,1946,-1159,-2850,-5149,-10748,
    -8521,-4541,-1584,140,743,3019,2429,-1840,1043,-1975,917,5410,1768,555,4260,2657,
    4169,4077,-1637,-2603,-4004,-743,3444,768,256,2961,3541,1690,-1120,922,-2231,-3560,
    -743,-3053,-3497,-1531,1574,420,-2188,879,91,1362,3599,4164,3173,-705,3342,3314,
    -3222,-2512,115,-396,835,1260,-1333,-2719,-2753,1212,787,-565,806,-2560,-618,2946,
    1840,1512,-1816,-2917,-222,-2033,-5463,-6265,-4840,294,3376,5115,6777,10106,9125,2483,
    5367,7212,2207,135,5792,1536,492,-2483,-5758,-5661,-9739,-7270,-9835,-6574,-1961,-685,
    -169,-2251,1149,1396,-3574,-4492,-1487,72,-729,-444,1565,125,-1024,1420,2468,3198,
    2454,5130,1946,2917,1864,-1111,4376,-454,777,1062,579,-333,1908,1898,-347,-2975,
    -589,2811,-1705,2541,1386,5647,6792,1806,1478,-251,-4178,-1816,1454,1570,-1536,-2043,
    -164,-115,2507,-33,-1236,-483,-2826,-1777,-1149,444,-1135,-574,-719,956,1555,-772,
    -1797,-4111,-512,-1956,-1328,1512,-1062,-2618,-2729,-2057,396,-1062,-502,4024,4342,2458,
    2657,5927,4753,3734,4212,-241,-2521,-4309,-7869,-12241,-13681,-12516,-12265,-7062,-4603,-2444,
    4135,-681,1574,2908,2246,4125,-434,-458,-2729,632,439,-2024,570,-1729,-2178,-5149,
    -5893,-5826,-5342,-1898,-560,1434,1623,1077,1888,5946,3990,1439,4,-4584,-4942,-5990,
    -8845,-6589,-2280,-579,3367,2763,1995,5405,5700,1690,-3541,2231,4927,1512,2966,48,
    -212,-2265,-7454,-8671,-7951,-7768,-951,830,4371,6951,4338,4507,850,149,-4444,-3681,
    -2265,-5231,-5632,-3183,1961,-1454,-2396,-425,1415,3014,1574,2183,1719,-1879,1280,2125,
    -342,458,-565,367,1106,2792,2840,251,695,1207,5338,5748,-1758,-3164,-637,-980,
    -7111,-8623,-2231,-2869,-9985,-4251,-6144,-5381,-5507,-5574,913,410,-1782,-468,1159,2541,
    1821,7207,7772,7217,7053,3043,3082,1333,3357,425,4850,1642,-4067,2299,1289,1811,
    2420,3541,512,-2685,1801,-1874,-1956,743,1681,2763,550,2599,2743,-3256,608,-1164,
    -2666,-2371,-4772,-2792,-2149,-2681,2840,2386,468,826,-2478,-2164,-3391,-4265,-1333,2864,
    4270,5043,1487,265,2777,2014,3106,7033,7285,8869,11497,9318,11222,4739,570,-855,
    -2719,-913,-1077,927,1666,2560,792,859,1927,4541,6768,3125,7946,7531,5391,3323,
    -6429,-8690,-9888,-11753,-9483,-2314,2164,2352,1217,5183,4594,3777,6782,5236,-613,-1927,
    -1913,-2893,-5908,-4830,-3695,-5231,-4782,-6473,-5207,-971,1898,7903,7690,3830,5676,4376,
    975,-183,-2458,1623,2574,2942,2463,-1468,38,1328,-1400,-1642,724,-285,2000,9,
    -1038,-1000,1106,198,-2657,-2439,-2154,-2178,6169,6647,3768,3140,-3376,-1724,-4763,-10048,
    -8497,-5666,-4202,-1821,1874,4033,8748,5217,5038,2541,-1429,1043,-1342,2086,-531,38,
    3463,3285,5057,1043,4975,7318,2434,7922,10603,6260,7342,1550,-3637,-3048,-1637,-2362,
    3946,2338,-1246,685,-2231,-3352,-2367,-1951,-376,739,-5019,-7154,-2584,2864,2086,-671,
    -4202,24,-2859,-4202,-2241,-3130,-2454,-2845,260,932,439,-2149,-1338,-1222,666,5758,
    5763,8033,975,-2077,618,-2299,-4458,-797,1855,-3927,-507,5169,3135,-299,-1487,-1961,
    -5869,-2333,-106,2304,2439,2207,739,2357,367,-3632,2666,-1743,-8425,-6888,-2700,-3541,
    -1840,-2763,-2700,695,-613,-2990,1956,845,-550,951,-2681,-2695,323,3241,2333,5632,
    4212,1159,-1444,-1386,357,811,328,-2628,-2782,-2570,-1019,-782,-96,-1222,400,3913,
    1990,5314,5004,734,-1371,-3531,-2314,-3497,-4951,-7570,-5647,-7753,-10710,-4995,-5661,-6086,
    -1227,-2314,-2473,-463,-502,5521,5521,-2135,-270,188,-3280,-7690,-6821,-3362,-6821,-5743,
    1801,3434,4826,6115,2275,1748,5294,-33,-2942,-1613,-2903,-1768,-3468,-2681,-2531,-6671,
    -4806,-1599,299,1004,1033,-516,1816,6024,1657,-2338,72,1024,-3521,526,444,-3231,
    434,2077,91,1251,922,1487,3154,5159,6188,7067,6768,5159,1125,-628,193,-410,
    -3550,367,816,946,444,-2246,652,874,-801,1217,3067,6454,4850,-2777,-2869,251,
    3400,1927,-425,-3062,-1777,-5743,-5966,-2304,-3000,-2091,-4603,-4367,-6207,-7425,-2304,-2067,
    -1473,-2048,4850,3980,-1323,120,-1217,937,1280,-1792,-130,1821,714,1454,1091,-2560,
    1565,-1642,-3758,2666,96,-2178,-628,1444,1444,594,-2676,1584,1637,-2444,1028,1458,
    3299,5893,7091,2884,2381,6951,4922,6898,6212,1570,1966,-2130,-2652,-3347,-5565,-8613,
    -8096,-2386,-5207,-3429,-1700,-4434,-5637,4,3231,2019,4333,2531,-512,1178,304,1787,
    130,1816,1038,2178,8990,4898,5483,7420,8555,10309,5429,5801,6753,2647,3149,-2840,
    -5995,-2231,-4130,-5130,-4101,3246,-483,-1439,2661,-1400,3053,-835,942,5922,4115,-2879,
    -5444,-4937,-7487,-7637,-9014,-4149,-5995,-5869,-2956,-1231,2657,7425,9420,3193,4338,7956,
    -724,-4048,-2391,-8217,-8439,-5024,-2961,1323,4555,5512,4294,6449,8864,8714,3739,4845,
    8304,2908,4830,826,429,-106,-3217,-758,2816,2270,1425,-53,-1666,-1681,-3584,-159,
    2473,2560,1236,314,1014,-748,-4400,-2149,1033,-1671,-2304,-966,-1705,-541,-164,2526,
    1753,2057,4642,2270,2028,1478,1183,-1400,-3603,-3400,990,2193,-879,-6681,-6545,-7294,
    -5434,396,420,4792,4637,7806,11227,8381,6019,6173,5806,-1342,-7000,-7763,-7811,-3985,
    -6787,-6913,-5594,-2478,1811,1309,7289,8550,2724,3256,2468,2526,-3338,-4937,-367,-2207,
    -328,-2072,-5772,-6144,-4135,-3367,-3888,2705,-787,-787,4193,7570,7014,7193,9536,1173,
    2589,-3086,-3536,-2149,-3570,-652,-2599,-2908,463,386,2342,4130,821,-164,1043,3739,
    -405,-4801,-2004,-1106,72,-3082,-4661,-3304,-5207,1835,942,-1449,2362,821,1666,3913,
    2753,-1125,-2932,-2980,-5217,-3396,-661,-5028,260,3449,-541,-2898,-1772,-1198,-937,724,
    3705,4033,2270,2787,415,251,-1144,-574,183,2115,850,-3671,-1574,-1227,-1053,-1381,
    1468,6531,2381,1309,1458,1719,-4473,-5231,-5545,-9173,-5347,-1193,792,-830,-3859,-1483,
    -1811,-4632,-5463,-8396,-6888,-5217,-8202,-8246,-2019,-1241,-1072,4014,3971,2729,2294,2545,
    1130,-2289,-149,-3487,-5115,111,1188,1410,3690,2758,318,1038,-67,183,1415,1468,
    7173,7946,3850,6033,2879,-2318,516,1072,1439,-1086,536,2429,400,3077,6985,3318,
    589,-512,-3376,-3333,-2826,-4869,-4033,-125,1449,734,1449,4144,-956,-4024,-4927,-2425,
    835,-2724,-536,-444,-1091,4120,2603,2217,3294,4048,6705,4541,1342,1550,492,-3275,
    -5830,-6555,-5801,-3618,-4444,-7391,-1806,-458,-4705,734,-1323,-1028,260,990,5425,3033,
    -1758,-1990,-376,-5275,-7111,-2603,-2299,-371,1236,-38,3768,3830,589,-536,-420,-1942,
    -2091,-4700,-2908,57,-2101,-3739,-3497,1149,1570,-516,2135,2183,-1057,3057,2743,1014,
    -3483,-1801,4149,-2246,-1173,1154,149,-275,28,280,-2231,-1429,1101,-4545,-5333,521,
    1835,-19,864,2381,1347,922,-202,2888,3096,4565,5410,6038,5000,2913,4468,497,
    -1425,-2613,-3106,-1285,2400,2371,5971,11884,5173,8019,8516,5927,7739,4594,5768,3164,
    4903,8004,7705,3753,3362,3077,1661,927,-2971,-1260,-1115,-1739,516,-2550,-4178,-2647,
    -8637,-6328,-7589,-9555,-5236,-5536,-2024,-2352,-1135,3449,608,-2183,-2270,787,903,-178,
    14,1521,2154,-5207,-5410,-2265,-690,4096,7115,3009,2599,1768,7632,8483,-4,1396,
    1763,5149,1975,-5086,-299,821,-4917,-2903,-2149,-4642,-3507,-2531,-2632,608,3956,7811,
    2086,-3053,1072,-188,-6937,-8202,-4777,-3541,-3613,-2492,-1661,-5492,-4410,3140,2980,1603,
    4512,2545,-980,-285,-1584,458,3188,3681,3449,1695,6323,4603,473,3932,6772,4425,
    5806,5125,5439,-2391,-4623,-2971,-3700,-1560,-318,4942,-1106,463,1560,-1246,3560,2130,
    -512,724,1507,695,1613,1492,62,-4367,-1608,-2280,-2391,212,-2507,33,2676,1106,
    787,-1487,-4473,-6294,-7570,0,-4391,-4903,-772,-24,-159,1275,2835,753,-637,-2512,
    -4048,-2695,125,-1729,-1724,-2125,-3574,-91,4468,8434,6855,9594,11637,10425,9855,4381,
    82,-2826,-3159,-5724,-7710,-3367,-830,-4463,-2623,-1009,-1536,932,830,-1555,487,19,
    -289,-942,-1144,1067,-2019,-2980,-2062,-6178,-1062,2367,1053,-632,2111,2473,-1289,1043,
    2531,9768,9275,9483,6159,1106,1275,1396,-574,-6932,-3236,-2101,-5053,-4975,-6864,-5884,
    -5473,-2768,-6091,-2840,323,3164,3207,-1072,1845,-1560,-4903,-4801,-4009,-7434,-6222,-6473,
    -5995,-9193,-7028,1096,603,821,-4014,-1410,3652,309,-879,1497,-1294,-1328,-2135,-5927,
    -5628,-5816,-4927,-5000,1555,2608,6676,11231,8531,4681,1995,1096,-2014,449,1748,-5207,
    -7454,-8748,-9748,-6753,-7671,-7579,-3169,-1169,-628,4294,6729,7125,8594,9077,7043,4400,
    1777,-642,-1299,338,-5574,-1516,246,309,-1144,-236,2159,154,946,-106,5135,6483,
    10082,10328,6202,5130,3347,130,-1429,-7164,-7444,-6314,-7782,-5333,-6695,-6903,-2323,-1376,
    -1956,2768,4797,4164,2869,270,613,2144,-1309,-5980,-5758,-5637,-5666,-9328,-8657,-5942,
    -4135,-2898,1111,2695,-2154,1140,1951,4483,5028,2236,1826,1657,314,-1724,-2835,-2236,
    -468,1178,6516,6628,4159,6333,3584,1396,1826,1705,3869,2130,2473,3304,-1975,-4309,
    -5188,-4574,-3352,-5125,-3188,212,2164,5028,1265,2642,5091,2782,4473,6043,4299,-2314,
    -5913,-2275,-3106,-6217,-884,-1251,-1033,-19,3613,4898,5555,2782,6082,7971,6362,7637,
    3270,6144,8033,5154,4874,3478,4038,2681,-4903,-2028,-2212,-6140,-4231,-3217,-3425,-4111,
    -3082,3922,3961,2270,5753,4574,3855,3797,-2835,-1555,-980,217,-4623,-9130,-4690,-2067,
    1212,975,48,-1816,-6057,-5193,-7024,-3787,-710,-3487,-1125,-2661,-1700,-1135,-4,1787,
    3772,4120,6458,9801,5444,5483,9483,2381,-400,3850,2357,-3512,-6086,-1304,-768,671,
    5521,4038,4236,3154,1256,260,-3473,-3492,-3884,-985,-4526,-2275,-62,-4396,-2676,483,
    3565,-439,-38,743,-1251,-2980,347,1410,3966,2864,1198,2618,2024,3531,2724,3024,
    5516,1111,-666,-1657,3405,5787,-3053,985,6202,-222,-2874,-1864,-3647,-3091,-3014,-3806,
    -6801,-5405,-1961,2603,2908,3628,3545,-299,-1990,-3758,-3898,-1840,-135,2536,3444,1777,
    2082,-3217,-1937,-2000,-3125,1086,-497,1256,2270,4893,6125,4763,4323,2473,560,-1792,
    -5033,-5212,212,2772,-1550,1613,4536,4294,5879,3434,3618,-922,-2125,-33,-884,487,
    -2975,-2434,-2652,-2888,-5454,-5497,-4342,-3338,-1207,-893,-236,-5603,-5830,1526,2710,-1855,
    545,2164,1352,2719,19,3869,1661,91,101,-3801,531,9,1386,2149,3188,2077,
    -840,-3724,-1323,-2019,-5985,-4560,3067,1038,-19,1396,1893,2671,362,2512,-1178,-144,
    2806,1705,-1260,-1676,-1400,-3835,-6695,-9333,-7584,-5458,-4318,-4062,-38,903,2830,1632,
    -536,3352,3328,3710,4144,8183,1449,-4739,-5154,-7705,-7768,-11705,-8188,-7236,-13202,-7521,
    -1975,-1763,-14,1207,1120,-859,4154,6734,4275,1120,-4816,-1111,-4966,-8043,-7183,-6323,
    -3874,357,729,5294,8589,1526,3507,4541,5966,5830,4603,6062,2454,-1497,-5067,-7347,
    -6246,-5352,-4014,1855,2995,1285,1908,7879,6101,-115,4512,2917,-323,-2478,-5792,-3429,
    3125,-1560,-3632,91,1951,2338,3637,6251,4038,4483,9371,6082,2782,1927,2908,2468,
    -314,270,-2178,-48,-1314,-3777,1932,-149,-5526,-2458,-5874,-4256,-7260,-11690,-11565,-11115,
    -7125,-7333,-5869,-2024,-1763,-217,333,-4652,-4478,-1318,-3425,-425,2864,420,4840,4579,
    2246,4444,1642,1951,3091,2028,4285,2507,5599,6468,4454,1927,565,-1357,149,2623,
    -1874,1420,2574,4111,3613,-3463,-1000,-5251,-3961,2908,-444,-6062,-2323,-2946,-4149,-7009,
    -11318,-7618,-2632,-3908,-4719,-3285,-1449,4376,4454,8410,4570,729,4077,4512,420,2251,
    7623,6840,5270,6463,9014,9125,8251,6922,5314,7299,7975,4449,28,386,-3685,-2579,
    -4985,-5942,-8632,-6024,2526,1405,3942,7014,9256,7236,164,3956,6077,-2859,-7758,-3589,
    -1734,-4038,-4352,-4487,-5850,-4434,-3159,1710,5362,1637,5024,8922,5415,1144,-719,-5603,
    -3990,-2685,-2367,-1516,-1874,-5845,-2850,-3014,-5937,1251,2420,434,-19,-2120,-1227,-439,
    1439,2995,6719,5985,2487,5782,7367,3942,4937,3840,3884,995,-1149,-3347,-3961,-2879,
    -4014,-3768,-2599,-449,396,-536,1613,5304,6304,5159,-2859,-3835,-4260,-5666,-7507,-8004,
    -7473,-7309,-6531,-1951,4135,9362,9772,7115,5594,6608,7227,8811,3265,-512,-1937,763,
    -685,-7120,-7908,-4275,-1917,-4652,3792,4995,4415,9222,8758,922,1227,-545,1077,4516,
    -1212,135,285,-927,-5483,-4690,-3342,-1584,-560,120,-1516,787,4000,1893,2227,-3198,
    -410,24,-1101,1294,763,2512,1913,120,4009,8893,6942,8159,3115,5772,5381,-3386,
    -2507,-5014,-6657,-7743,-8425,-3260,-5067,-7942,-5386,-3671,2681,318,-5985,647,-1280,-6371,
    -2685,-3270,913,-183,497,-328,-275,2594,3647,2420,3086,5637,5632,3362,-458,-1347,
    -845,-1608,-5657,-6879,-2584,758,-1913,-101,-1801,-3705,724,2830,4323,5782,4995,289,
    971,140,-937,2468,2956,4400,1806,429,222,1120,1265,-1024,1512,-3671,-178,458,
    -2096,-1096,231,-2299,-4086,2956,-536,-927,-3101,-2777,-4772,-2647,-1724,-5082,-676,-391,
    -4425,-1830,-1115,-1657,-4893,-5086,-1898,-2816,-6483,-5541,-3671,-7859,-7545,-6000,-2550,-2048,
    2371,7613,6570,4251,1922,1888,2144,-386,1724,2033,-961,1937,-647,-3521,1057,-1536,
    -2000,3565,1371,613,2425,-2028,-468,-2193,-1106,-1106,-3280,-613,1251,-1178,-1227,647,
    2961,1574,-5599,-1043,-2579,-550,1579,-1512,-144,-1086,4,2405,-1062,-5135,-4106,-328,
    1077,7415,4772,4434,10425,8681,3415,-299,927,-2091,-7652,-6478,-8724,-6304,-2966,-2985,
    4927,5922,2623,169,1879,-5314,-5613,-3405,-5101,-5594,-5309,-5376,-5342,-3637,-5106,-4367,
    -2589,-396,1183,3004,4859,4937,3386,4289,1690,-681,-3082,-913,-1043,-6009,-5632,-9961,
    -6608,-7270,-1338,-159,898,5695,3062,5140,5719,3280,4864,5357,0,299,-2371,-1173,
    -1072,-2067,-120,2497,3473,6797,5801,6222,5787,6391,11173,6410,-1367,-2980,-5202,-5536,
    -1323,-2135,-2806,1289,-1135,-1613,4516,5309,4106,1492,2314,2521,-1859,-1420,-3314,-4599,
    -4719,-647,-835,4415,5772,2304,8487,5927,9314,13719,10826,9231,11492,7275,4932,1434,
    1091,193,-1908,-4618,-7995,-3014,-1149,-1946,2700,2990,3797,1787,1067,-1314,-6579,-3690,
    -3487,-3053,-3478,-6101,-8483,-5985,-6164,-10173,-3391,-1352,-961,5951,4091,3024,1971,-603,
    -3381,-4550,-2135,-3111,-1879,2038,3096,5135,5487,4072,415,-342,1835,5536,4458,6753,
    5676,6096,4845,-695,-1024,-3541,-2280,-3772,-24,2251,2367,758,-4536,-502,-3415,-7584,
    -2801,879,995,-956,4072,7700,169,-6628,-3666,-1768,695,-2719,-3652,-1753,-4613,-3285,
    -2971,-314,3091,3207,2415,4231,6603,2937,1642,1463,67,3270,2903,-3217,-6357,-7753,
    -5869,-3454,-1758,3256,5623,5400,5101,5618,6724,3874,1816,4376,516,-4951,-2714,2550,
    -5227,-8579,-9207,-8690,-323,3990,2884,6082,5333,3024,2806,444,-1917,-5053,-4057,-6260,
    -2724,-2400,-1565,-1763,-4768,-5183,-2444,1328,-1521,-985,449,4347,3835,2792,2661,2198,
    2676,188,-903,1463,3748,3188,5275,4632,3405,1845,9946,7927,763,3917,5396,1299,
    -719,3173,2608,1787,-2135,-4830,-1236,458,-2057,-1154,-4299,-6188,-1531,-6198,-5111,-4222,
    -4995,-2202,-2289,-2396,-5140,-1275,2053,1101,-410,-657,-1623,-2888,-3801,371,-96,-618,
    2594,5777,1217,2386,4971,2946,6724,6154,5826,6570,3067,-2840,-4304,-9454,-6231,-6913,
    -8024,-2256,-6565,-9599,-6763,-908,-3541,-1246,3202,2014,-154,1874,4869,3676,-850,-8053,
    -6323,-7256,-8033,-7545,-3985,-7574,-5536,-391,256,454,-932,-734,-449,2328,3772,2492,
    5840,7188,-888,-2338,2309,-231,-2323,-4671,-5415,-3608,-6275,144,-405,53,246,1801,
    6367,4647,4497,4164,-125,570,-173,-3304,-4299,-5241,-6657,-6956,-594,-777,-1971,1574,
    7280,6922,8106,5178,-1536,-1236,3367,3985,333,-405,-3318,676,1739,2758,2492,840,
    4299,7149,6971,3516,1285,2309,2768,-2067,-2874,-3294,-4164,-5207,-4845,-5169,-4792,-2942,
    -2937,-2125,-2647,72,1613,2314,1400,-826,-4314,-1318,-2705,-2135,-1724,-4043,-3231,-5579,
    -763,-2695,-2903,-6710,-6125,-4806,-458,6091,14,1642,4850,1768,-2338,-690,3318,-1265,
    468,-3676,-5405,-1251,-478,1062,-4299,1289,2028,2652,5082,2497,6043,1570,3898,6120,
    6898,9169,1550,5642,5729,48,-2917,-1555,-4,-961,2357,507,-2260,-4700,-3521,-4830,
    -9198,-5888,-2000,-5922,-4845,1009,260,1502,1212,415,3946,4526,3091,3338,7782,12666,
    5265,4632,4086,4019,4434,4386,3657,183,-260,-966,3985,3840,1676,5695,4043,5478,
    5333,2647,2458,-3937,1879,1357,-1009,-169,207,-1942,-2434,864,-2386,1149,4946,1111,
    -985,-3560,-2318,-5251,-2932,-4,-2942,-922,-2483,-1463,3449,6082,8613,10570,7086,3106,
    67,4468,2067,-1879,-1618,1975,-2251,-6178,-3932,-4565,-1753,1328,1898,-4623,-2685,-429,
    -2004,-2879,-7541,-7376,-3478,-3492,-3299,-7086,-4217,-1666,1362,1893,6280,6599,-246,5434,
    2376,3599,7666,3028,-2560,516,2922,1062,-1550,-2729,2149,3014,884,1285,-487,2038,
    236,-454,2014,-1072,-3265,-1405,-1260,-772,-898,2270,2903,1729,4507,497,-3497,-3004,
    -835,3570,212,-4120,2381,-265,-6589,-5043,-4570,-5618,-3758,-2231,-594,3753,2628,4753,
    11391,3608,7260,6478,1004,1545,-666,-1516,-2526,-7135,270,2024,188,5599,1347,-661,
    -1555,1241,33,-1280,-3304,-4632,-2260,-2178,-3714,-3787,-1608,2169,-1657,53,4710,4338,
    903,19,-376,-4323,-1734,2705,212,-4367,-3560,-3502,-3753,106,4719,5256,1570,6285,
    6927,3913,5280,4758,4797,-2961,-323,-1497,-5971,-8082,-6342,-4362,-7768,-2057,-1560,-2985,
    1280,309,-135,782,318,1101,-1144,-1695,-729,371,-2420,1454,1086,-3434,-2874,-2734,
    -2149,-1898,4149,4840,8333,8966,8429,7908,149,4439,1256,-3840,-5879,-5845,-3816,-5468,
    -2835,-3014,-4961,-6101,-4855,1729,1623,1193,4314,3154,478,-584,-1202,-2801,-3014,-2246,
    -3053,-8956,-8304,-5149,-6028,-4782,-4212,-6483,-1541,3038,1091,-1541,-845,120,-420,-1280,
    507,-603,-4676,-3734,-5207,-7386,-3893,-5067,-2429,1154,1391,2608,2115,1695,3217,3637,
    1318,-444,-323,-2183,-5787,-4492,-6463,-6826,193,-1096,-2840,700,-1323,2657,4207,3458,
    4338,3826,8362,5603,24,1816,1927,2845,-1033,2647,3473,1222,2961,5323,5077,1647,
    -96,101,-478,-1096,1826,3067,-734,-1589,1140,-2425,-908,-1772,-6396,-6096,-6971,-7801,
    -6652,-7908,-2806,-3772,-7647,-2028,714,3932,3130,-1198,478,1995,2516,4652,4333,1903,
    77,1304,545,-1536,1956,-5024,-5956,-1082,-487,-3400,149,4207,-2903,-2555,-2541,-874,
    -1922,-6429,-3671,-7724,-2869,5038,3381,3449,4024,4140,4207,3835,1323,2357,951,1478,
    1753,-217,-599,-6405,-3309,-1792,666,3178,463,2695,2526,7545,10091,9188,7719,2381,
    4144,4657,-946,-2009,-2956,-1502,-2681,1487,-980,202,-3647,-1227,3251,995,3130,3628,
    4922,2560,3149,4314,3700,3420,6000,7004,10429,4869,1913,497,1589,-1913,-6589,-6144,
    -6618,-2719,-2565,-3169,623,1932,5140,5091,4492,4217,2579,1608,-3516,-6642,-3826,-4932,
    -10009,-9676,-6516,-3454,-3560,-3502,-67,-1000,-5173,-338,4734,4676,4371,4188,3671,425,
    -5444,-9357,-6932,-2990,-4869,-5487,-536,4125,7173,6661,3729,6473,8980,6859,6217,2797,
    2526,2000,-792,-3657,-3502,-806,-4342,-3681,-4338,-637,-154,951,3628,9584,13057,5758,
    2671,-1265,212,1048,1154,-2570,-3478,2371,-2536,-2835,130,700,4454,7985,7782,6695,
    5415,3101,5782,2454,-400,-2140,-2995,-3275,-3594,-5285,-4391,-507,222,1792,-492,-2797,
    -222,1323,-2144,-5342,-2840,1072,1014,231,-2338,-3371,2333,-231,-6502,-299,1942,314,
    -125,1314,-3666,-2391,845,-5270,-3743,2927,4309,5333,2869,4386,5782,2429,8444,6975,
    6367,2386,-1980,-2990,-4270,-3971,-5449,-2396,-2067,-2227,2391,3565,3314,3642,1806,-1521,
    -1352,-1053,-3125,676,1975,550,-1149,-1550,3043,1323,-830,835,-101,642,4038,2106,
    1618,-111,-2685,1743,3879,-82,-521,-2028,-1096,-478,-3444,-1449,956,1299,5536,1922,
    -1690,971,-3028,280,1004,3526,-1927,-2961,-922,-3705,-4811,-4120,-2019,-169,458,516,
    115,4550,5570,2299,3241,2362,6913,2797,1111,-2608,-7743,-6874,-10333,-8908,-7328,-5227,
    -2637,-3198,-400,478,1260,-632,1990,-1685,-6241,-4082,-7289,-3357,-2787,-4236,-5966,-7613,
    -6980,-7671,-3333,400,1932,1917,7183,5526,-285,-516,-642,-2743,270,265,304,-4077,
    -8260,-4492,-5932,-8183,-5859,-1859,-96,2526,473,3396,3526,5777,3951,3357,4608,4623,
    4014,1028,-1734,-1386,-2183,-8202,-3734,-2739,-4695,140,4753,3690,2280,-1637,1652,6637,
    -541,1086,2053,-2256,-1159,-3710,96,3487,951,2454,5072,6681,3908,4647,3584,4685,
    1603,-1545,4685,-608,-961,869,449,2666,3299,-512,-5265,-7893,-5077,-6946,-6082,-9149,
    -10729,-3632,-6695,-7782,-7294,-2125,-1724,-2048,-937,946,1536,1555,1231,-1821,-2270,-4188,
    -6429,-1797,-739,-3579,463,5043,8111,7497,6357,6681,8835,8256,8130,10091,8004,7352,
    1130,1391,2183,-1067,-536,-2004,-1415,1869,3478,2072,-57,-1009,-1874,-4376,-3144,-468,
    -2579,-7642,-6367,-7681,-5980,-5618,-1589,-1198,-4468,-1637,-1473,710,1458,1120,1584,-1280,
    1521,637,1454,3507,-400,1178,3507,4835,231,2893,4850,7053,11492,9927,8497,8792,
    5961,1922,-2318,3772,1565,-1024,33,-91,3352,439,-1565,-1545,-2444,-714,758,1888,
    1217,1700,1265,-2874,-33,-1135,1246,-2589,-893,951,2101,188,1270,1251,-521,410,
    -1207,2975,-618,77,-478,-5816,-8710,-10381,-6483,-1323,-816,681,173,1019,2077,-3304,
    149,3821,1285,4,-690,-2516,-4449,-2739,-2478,-2173,72,1830,927,400,1859,5009,
    2512,2676,2000,-574,1521,2806,7241,7164,4333,5420,1628,1879,2154,1014,4,-5314,
    -3096,-4454,-7830,-5212,-5801,-2917,-4439,-1376,-106,-1927,2169,6173,6893,6618,10140,5555,
    4850,4135,5135,1855,-3381,-4801,-2285,3507,3449,2734,3396,3154,3623,4555,5642,1956,
    1309,1816,-2169,-275,768,1251,1309,816,-2555,-2449,-3275,-6115,1207,1980,-1024,671,
    -1797,2797,2425,-222,5628,1371,-1531,-3603,-7618,-1700,-2149,-6048,487,-705,-748,2285,
    1671,-396,2082,-2188,-3173,0,-1159,3212,-545,3560,3507,367,5222,908,850,4357,
    -1840,-1628,222,-4299,-6265,-6888,-8903,-6376,-4637,-3101,-342,-661,753,4507,2768,4391,
    7371,6251,6086,4140,5787,-1637,-4560,-3782,-9603,-9019,-9792,-6922,-1386,-289,502,5608,
    5371,-1193,149,3874,2971,2062,4125,-1004,-2164,1483,1671,-628,-1888,-1362,-5864,-5444,
    -3739,-3705,-1570,4106,3043,6009,2951,4178,4405,-1265,-2492,-6637,-5270,-8101,-8333,-9579,
    -8956,-5874,-6705,-6642,-2111,299,5217,5492,2449,5014,4512,2951,792,-3913,-4082,-5362,
    -5695,-5574,-5772,-2449,-2647,-3541,-2570,-1536,5879,7579,5362,531,-2507,-1927,-3410,-5570,
    -3898,5536,5101,4792,4681,3632,6429,4454,4483,4231,4357,5222,1396,1120,270,570,
    -1342,-2251,-2777,-1942,-2613,-2589,-681,-5425,-3304,657,-787,0,-2980,-1603,1304,-734,
    -3439,-2000,-1077,-1782,67,2154,3222,2637,2777,4714,4318,1260,4149,5304,1082,-304,
    -2289,-2115,-608,-2975,-985,-4594,-7666,-512,-695,-5285,-1362,9,-3985,-772,2478,-1739,
    -3000,-4797,-483,48,-2164,-2159,-1512,-2285,-4458,-2386,-275,1135,3642,-1193,-2468,5840,
    4531,2077,318,3256,4309,-497,144,-3830,-6545,-6826,-5425,-3140,-4400,-5758,-2531,-700,
    -1487,-830,2000,3236,-164,937,-3695,-4975,256,-2410,-2560,-338,1487,5246,8391,6826,
    7884,5599,6536,5879,1285,1516,2565,7980,1710,1874,6246,33,-1236,1893,628,1864,
    5314,7294,5961,2787,4487,5806,-1434,2589,5874,2381,1714,2183,207,1884,1850,2855,
    1463,-937,217,-3449,-3120,-3908,-473,-826,-5724,-1821,140,318,-1758,-2666,729,202,
    -265,2014,3072,-381,-3777,-946,-357,-3342,-4420,-2980,-1193,357,1768,-3758,-623,2695,
    425,-497,5164,4801,2009,-710,-3333,-2072,-4874,-3381,-2106,468,2140,38,2106,2405,
    6038,3014,995,3719,-2057,-4217,-3811,-1637,2599,5367,2806,1009,2884,1473,-62,-2024,
    -584,1966,-328,24,4777,4391,4115,-3135,-2507,850,-400,2671,3154,1787,772,-193,
    -3507,-1386,1845,178,-4048,-4884,-3183,-2724,-4956,-1396,792,3371,2628,2541,4405,5768,
    2884,748,-1603,-28,4386,3043,2975,-3072,-7913,-10014,-7603,-3850,-1811,-874,-2594,2043,
    2816,-3144,-400,4536,478,-2526,-2429,-3623,-1057,1309,-4014,-6966,-763,-33,3135,6893,
    7120,9816,2130,-1589,-2990,-2256,-5106,-6768,-6710,-11888,-7212,-4685,-4700,-111,-531,1347,
    1753,2956,1299,1966,12536,10333,8280,10985,7917,4227,3946,2478,1188,859,-816,2777,
    6425,681,2927,4980,5632,589,-86,3309,2463,-1623,-2425,3671,-1251,-3652,-3685,-5531,
    -531,-173,183,-28,-2236,-7004,-7570,-8821,-7483,-632,-2681,-1845,1801,-473,-9367,-2835,
    -439,-2536,367,-3057,-3410,2816,82,-908,5227,1173,-1555,-541,-468,884,1734,304,
    -1357,-1975,-1251,-2797,-1328,-2884,-5903,-4154,-2072,-2516,-3434,-2806,-1502,-584,-1507,1507,
    2661,-125,3507,376,1570,3917,2565,6502,-1130,-3149,-1429,-1874,-2695,-1859,-2338,-4381,
    -4323,-1410,-1917,-4942,-3579,-2318,-410,-2642,-2053,2879,-9,-3739,-1990,-1990,391,-4033,
    -1555,2879,391,2420,2188,-1724,-2690,-314,-1429,2603,3777,2347,4903,5637,2014,405,
    -3396,758,-2082,-5685,516,265,8507,10603,4932,7169,3429,3067,-202,-5922,-1463,-3623,
    -4212,1289,-2550,-4188,-3700,-6695,-1681,-1173,-4729,-2338,-1661,-2371,-357,-3700,-1072,222,
    -5864,-2400,1487,4256,4869,1782,603,3101,3531,1304,3966,-507,-164,434,-1666,-3309,
    -2845,-4729,-6971,-1212,-3183,1217,6285,5521,7797,4333,1425,2251,-1217,-9391,-5850,-3874,
    -5149,-5864,-6685,-4381,-3637,-3294,-3101,-396,2599,2869,1613,3729,7202,5512,7415,6666,
    1884,2599,2265,3748,-1758,-53,1845,260,801,3618,2763,1014,2420,1985,1028,-3700,
    -1874,-289,-1420,-1183,-1086,-3115,-2420,-5492,-6072,-7908,-3908,-2705,-3338,1367,4299,6173,
    3574,9164,6705,4975,6632,1898,695,5753,1623,24,1154,3236,4628,2685,4507,4869,
    1173,-1280,-1178,-4714,-149,1850,1043,-304,-3512,719,-1033,-1169,-4637,-5840,-942,4135,
    2371,628,4285,2739,3004,1647,2570,2236,3734,3879,3028,-1217,-3792,-4903,-574,1917,
    -473,2652,4869,5642,120,2526,3980,1072,-1811,-3024,-3763,-1342,-3111,-8714,-5845,-4227,
    -6589,-10502,-7251,-5700,516,2859,2845,6154,5193,3169,4966,3444,855,-3628,966,-1299,
    -5405,1657,-2671,-1463,-2294,-927,3144,806,2975,478,2579,6478,4917,7608,4352,2202,
    1628,-96,328,2507,2840,2652,-53,323,4217,2753,3096,4115,5067,6033,7342,3840,
    1685,3874,-743,-1067,299,-2975,-5942,-4106,-3657,-4657,-3483,2115,5473,3555,4526,6927,
    4927,367,589,-652,-3545,-1120,-2299,-3386,405,1545,2932,4801,570,2178,3357,-2033,
    -2033,285,-893,1642,-3700,-6072,-2198,-4169,-3777,-2545,-371,-1429,-603,6777,4743,-1628,
    1942,1400,2004,1425,3729,8173,8091,1608,1342,86,-207,-3903,-2850,-743,-4323,-410,
    -6140,-4714,-628,-4821,-3932,-2212,-33,1570,2328,318,4280,2024,0,-560,-4149,-2391,
    -6753,-1198,961,-5487,-3545,-2285,-8236,-8985,-10120,-5975,-6743,-5028,-2536,-3043,927,1425,
    1053,3367,3275,-19,2502,4091,1483,4797,743,893,2396,-937,-3492,-1396,512,-2719,
    1734,-1512,-3043,-869,-120,304,-164,-1657,-2362,-5400,-8072,-6541,-3067,-3188,-2140,1415,
    3304,2917,-458,299,3806,1183,2758,584,-961,-1864,-4275,-3521,-5106,-6241,-5173,-6946,
    -3797,-1874,-3966,855,-193,-1966,-1512,-454,724,4502,4318,7270,5106,2676,2140,294,
    -545,-72,483,4671,8710,4579,4318,5000,1666,-497,-3091,-3560,1328,545,-212,-1724,
    -1144,-3391,-1246,589,-2700,-3115,-120,2797,-1908,-826,4859,-618,333,2009,-53,-1521,
    -743,1014,3309,3739,-285,-125,-2705,-1342,-1946,-2434,-913,-294,-2700,-502,-2463,-86,
    -1507,-1913,-657,67,3193,632,-1497,-4985,-5328,-9082,-10260,-6946,-6661,-6077,-5425,-2227,
    3391,3821,4927,6734,9299,6570,4710,4801,2198,-3178,-1280,555,-903,-1120,125,-975,
    -3613,1280,-2463,-652,1217,-3565,729,-782,1338,-3729,-5400,-1492,-6043,-3304,-3478,-7024,
    -3859,1241,-473,-2410,1410,-1898,-908,5671,4053,6207,8429,7864,6270,1652,-2400,-2917,
    -1932,1318,1135,1618,-3222,-6521,-4400,-3091,396,1217,3468,3101,2231,2927,396,173,
    -1642,-1053,1391,3154,3739,1280,3347,3647,2386,473,2806,3792,7135,4492,5879,8893,
    4328,5149,5502,6666,7980,3811,1265,-333,-4758,-3439,-7415,-4159,-2971,-2362,-4057,-3758,
    -265,-1623,5265,7289,550,-3526,-3811,-4270,-5777,-6323,-6743,-3541,-7840,-8782,-3734,1231,
    1700,855,4671,3115,7169,6661,4125,2743,3458,4241,304,-1246,-6082,-6067,4096,7309,
    10101,16000,15787,14111,13077,8594,6449,8314,4550,-1014,2676,-4512,-5985,-3917,-5850,-6966,
    -7338,-4734,-1415,840,2415,1135,507,-173,-6657,-4864,-4739,-3149,-202,-7062,-6695,-1681,
    -777,1222,4,560,3623,2371,-864,1429,3492,6473,4652,3995,2632,4256,6908,5772,
    2594,801,3144,1806,-120,-5400,-7864,-7318,-7570,-2086,1130,-2149,-3439,-2594,-3270,-5724,
    966,719,371,5217,1855,3855,3198,1458,-3082,-695,1231,-734,-2265,-2009,-2000,-5193,
    -6574,-5285,-5178,-4642,-2835,-2826,-473,-787,2000,599,2719,4797,3608,-371,198,-3657,
    -7415,-7371,-9531,-6256,-3449,-5512,-5603,-560,1396,4632,4618,3874,1391,3942,1705,-1942,
    3386,637,2584,-33,2096,6028,5913,6033,2289,3309,1217,-149,-5294,-309,3483,3057,
    6874,6352,-1869,-1444,-2608,-8265,-6898,-10888,-9256,-6787,-77,352,1091,4565,1048,3004,
    3444,3855,4584,1584,-3439,-1869,159,-67,463,623,-1135,792,603,-2879,2772,3623,
    4106,5739,4772,6415,3690,-3357,-159,-1922,-7468,-12028,-9454,-6898,-7821,-3758,-4217,-1497,
    859,-304,1946,2753,1198,2917,898,-516,-2019,-4241,-5502,-7483,-9541,-9188,-6821,-1946,
    1415,2908,5734,4222,2632,4086,1864,2454,3260,6285,6589,2299,1743,-1159,-574,-169,
    -4434,-4908,-4405,-2956,-193,-2603,-173,-381,429,4101,3212,4666,2985,1599,2550,101,
    -6734,-4130,-5734,-6536,-1318,1077,6806,5628,6202,5908,4570,5579,1091,-2357,-405,-3811,
    -3545,-6299,-8004,-3207,-5236,-5951,-4574,-724,-2666,-1333,-1685,1415,4202,1492,3111,5154,
    801,-864,1516,-2502,-2526,-2695,-4864,-6835,-4734,-1125,-685,-1231,415,-3048,512,937,
    -1768,-1415,-2391,-1115,1314,154,2661,6246,2932,3956,1753,1028,705,-2971,-1801,-3169,
    -7753,-2323,4449,3140,1251,-2550,-1584,-2164,-5086,-5917,-4946,-1613,1681,-1681,-1130,1033,
    -4048,-2164,-1502,-2971,-801,3159,3797,2835,4661,4444,4734,4130,1980,2067,-115,1768,
    1782,352,-241,922,4028,3000,710,6256,7130,-1821,-3275,-140,-3468,-632,-1260,-2130,
    -347,183,-265,5376,7768,5884,10695,10797,8159,7724,8690,8676,9405,7874,1628,2623,
    -256,-4748,-3613,-5323,-2371,-2400,-454,-53,-956,1033,7251,6739,4584,1990,1946,347,
    -2115,-275,1111,-4975,-7531,-980,-2202,-38,1801,2231,3826,3159,1072,806,1473,2154,
    874,913,2772,-3835,-4473,-6579,-3903,-3444,-5338,-5106,-4835,-1777,-3632,-1309,1328,1898,
    1647,-594,-2787,-82,-3714,-5193,-4874,-5782,-1594,-3458,-869,-1714,-48,9347,4565,3425,
    5429,4884,5685,3652,1159,1396,1115,-115,-4000,-3797,-3236,-628,821,-1560,-3869,-4903,
    -8855,-7666,-4492,-5884,-101,2980,1922,2787,7937,8367,10932,11594,3787,2193,449,-202,
    1840,-526,-3874,-3347,-2207,-1458,-3265,-526,5888,1091,-835,4193,2985,1536,2531,4695,
    3956,3884,4826,1188,-2531,-9376,-4763,-2942,-4111,-748,1038,2545,1507,2111,893,898,
    -212,-2376,-913,-898,-2888,-352,-101,1227,5816,4908,7729,6666,3874,3579,1594,-3951,
    -3120,-1468,-3270,1594,-294,-1888,-3695,-5429,-5463,-2700,-2661,-1763,1888,-1990,-1613,3613,
    3729,1169,-3188,-1864,-2178,-2884,-2647,-6057,-6082,-6806,-2541,-3811,-985,3004,6173,9198,
    6082,7893,6381,3768,623,-1734,-5579,-4028,-1328,-2913,-507,-96,1966,2632,1840,5434,
    2410,3497,7333,6637,4086,-2328,-4589,-4077,14,-4420,-4270,72,-971,-405,1536,-1507,
    -2396,-135,-429,-3024,-1193,-1463,-2033,2130,-690,-5555,-7565,-5700,-2033,-5541,-3371,-2173,
    -3289,-879,-19,4594,2217,289,1101,-299,-5492,-4043,-2502,-5072,-9053,-9739,-8961,-8913,
    -7111,-2903,-724,1091,4381,5739,7111,10439,7545,6458,4135,5840,9850,8458,6333,3507,
    2043,512,-1560,-367,-4816,-5309,719,386,-1903,-1256,-2555,-4260,1376,-2768,-5169,-4454,
    487,96,-1879,-2879,-1903,-4000,-4265,-1922,-4772,-5140,-3840,-2903,-714,2043,-3217,-4763,
    -2869,-309,3135,2072,2884,3256,4995,4014,5449,3869,2164,-1352,-4275,2922,1062,-2487,
    -2599,-1294,-3570,-7120,-4845,-990,4763,483,24,3743,2512,1512,-507,2231,-2285,-2270,
    -154,-2318,-5188,-7971,-5888,-3082,-6120,-2560,4024,2391,3420,2400,5144,4637,2739,3111,
    231,-3028,-5381,-6169,-10318,-10444,-9521,-6555,-869,1584,-1772,5521,6280,3120,3541,1555,
    3405,2125,2652,1917,-202,-2362,-5516,2362,3188,3028,7903,8429,13956,13681,11685,10676,
    10338,5043,2198,3483,-942,-2198,-2260,-3729,801,1473,483,1565,3439,2599,6850,6545,
    3304,4458,2492,3115,-3579,-1850,1845,-4333,-1705,-2893,-5038,-2400,-2154,-2777,-376,1265,
    -4125,-3449,-2768,-3835,512,-3115,961,526,-2560,512,985,5173,19,2705,5487,-400,
    -1734,-671,-2400,-1028,-2753,-2647,1420,-3666,-3246,-1231,-4748,2536,5565,1115,4990,2507,
    -1758,-1855,1652,2531,2845,1391,1531,7913,4429,3410,2589,1072,-1193,-2729,14,-3734,
    -1048,-159,-7449,-3362,-623,-1835,449,7212,10140,11009,14207,10371,8236,3420,821,594,
    -1149,-2183,-1618,-4560,-5531,-6352,-4198,-5995,-5371,-1555,821,1603,-4256,-1632,-3681,-6526,
    -8241,-3473,1782,6043,3647,4758,4420,-101,-285,545,3618,3545,6212,5164,5314,9975,
    5053,5570,2502,4,4231,1425,1497,-5096,-8096,-8550,-7690,-1009,-2096,-3473,-159,3043,
    8289,5574,5212,4347,111,-4338,-6661,-4922,-5405,-8193,-9328,-6154,-3227,-2671,2806,4502,
    2739,3946,1169,1932,2053,724,164,-1652,-7971,-7550,-7429,-6859,-2222,-4338,207,-850,
    5782,8299,3227,4280,6458,7932,3599,3154,5579,2280,82,2710,-768,-1159,2135,4159,
    231,-1400,-275,-768,-289,-1251,-1946,-3328,3082,2314,169,5043,-183,-2492,-4246,-3594,
    328,2908,-2806,-3545,-4260,-11318,-8328,-4115,-5009,-5053,-4410,-4719,-5652,-884,-1710,-5096,
    1908,-734,-2072,3342,734,-2719,19,942,1811,1714,1671,3787,5140,6507,2169,1734,
    -1236,-4120,-5966,-2024,231,-3038,2966,4483,4347,3840,5371,2637,4149,2792,-850,1246,
    3396,-705,-3285,816,-2289,-2033,-5072,-5879,-3053,-5908,-4893,690,-3014,-6265,-1888,-3840,
    -4304,-835,3275,-4169,-3623,-3202,-7487,-2212,-1082,-1942,3874,3429,3410,5188,3589,2628,
    -748,-1642,-3748,-507,207,-2251,-3111,-5710,-1734,2077,2478,4483,4212,3531,-144,1806,
    3647,2183,512,1004,-173,2657,5362,1342,-695,-1082,-4231,-4599,-1739,-3178,-212,-739,
    -251,1724,-497,-169,-1695,-1695,884,-4381,-6666,-1666,-3676,-2545,-6062,-3183,-4227,-5381,
    3956,705,1579,7386,753,202,1541,-1091,-729,-2169,-3256,-5009,-4927,-3106,-560,-5120,
    -2149,-67,-1468,-2019,-1101,86,-144,1980,3033,1545,-2541,-14,-38,-4661,-7309,-3859,
    1579,-2371,-937,913,-3159,-8198,-9115,-2251,-3309,-1454,-1125,-884,5096,4816,4951,6714,
    5347,2004,3937,2922,1497,3391,3487,705,1676,2545,3980,5869,3927,-589,-439,-1589,
    -2623,3318,-53,2463,5091,1077,1917,714,1463,-705,53,2647,3405,4439,2468,3285,
    2922,3318,1917,1903,1062,-1072,5995,4763,4468,3434,-574,1101,3444,7473,5811,6739,
    11072,6748,-1990,-1154,-140,-869,-3386,-3565,57,3685,-922,-1937,-1077,-555,-3487,1985,
    1169,-5570,-884,-6763,-4260,-1086,-1647,1666,-285,2845,6463,5516,6309,2318,1502,2922,
    2222,4342,4410,67,-1545,-1241,-589,-391,33,927,227,-2879,-2990,-5159,-7367,-5241,
    -4106,-7004,-7903,-9463,-9748,-7381,-4734,-7072,-4748,1497,-975,4550,8159,5294,6144,4864,
    3884,2458,-1830,-3724,-2420,-681,-3545,-4637,299,-4019,-3797,3318,236,3888,7512,3869,
    1367,1700,-236,-4850,-1700,1342,946,2840,8328,8951,4811,3550,2236,1164,-217,-705,
    2154,2743,1478,-1550,2502,4381,-53,-3193,-4816,-5560,-6231,-1787,1086,-1173,-5661,-1072,
    2091,-1748,-1898,3115,371,-2893,-1304,-1314,908,2222,-743,3154,5507,7521,8352,7801,
    3845,1381,3560,1434,111,-2429,-2753,-130,-599,-3130,-589,1995,1386,3971,6038,4371,
    4299,3719,5971,6835,4768,6971,3806,4521,1777,-4913,-917,-3739,-3647,-3690,-2917,-1541,
    -4739,-5850,-2545,-2415,-3202,-792,-265,-874,154,-43,-3618,4400,4565,-2748,-3719,-3004,
    -1710,-5082,-4067,-7420,-7256,-4695,-5299,-536,-1328,-7318,-2845,2874,3096,3381,3835,4695,
    3753,589,4434,5516,-632,1444,-1565,1468,3995,705,-792,-2637,-3067,-1342,391,-2526,
    -1256,4,-2053,-2120,5314,-1304,-4251,-2067,-1985,-3391,-5309,-1125,-1483,246,-3840,-5830,
    -2768,-1797,-5603,-652,-903,695,4714,-2763,-6062,-4120,-1410,260,-5265,-5004,-4202,-8893,
    -7613,-5777,-4864,-3299,-1362,1666,2714,3439,3932,4690,7502,8671,4550,6227,7400,-917,
    -1106,1942,-502,-2903,2140,1763,1000,2483,-1173,753,4227,-5420,-1096,6449,352,1942,
    -2826,-2454,-1874,-5951,-1541,-1231,-2449,-2444,-1246,1207,2584,2275,6362,5483,2840,642,
    289,-5212,-8053,-6946,-6009,-4164,-1000,2893,2227,-106,-3285,-5719,-9077,-5241,-5536,-1599,
    1903,5975,6927,2207,2637,2183,2154,-236,-3942,-6497,-2038,-2565,-4603,-2246,-3613,-2980,
    -753,-1492,2135,-908,-3183,1753,4120,3637,251,2198,956,1830,478,840,-1434,-3966,
    1483,-4294,-5048,-3434,-1840,570,-6149,-1748,-2695,-1724,710,-2594,2144,4840,391,1468,
    2400,1792,4748,-927,2526,5971,2483,3342,2942,6241,5014,8111,8125,1700,714,1019,
    777,-1695,681,2492,3502,2188,-884,-251,801,2009,1231,2516,7763,3700,3212,96,
    -1628,2086,-502,1285,6154,6183,5507,2149,608,-1932,-1874,-1753,270,-2236,-4333,-357,
    1521,3101,-657,-603,3236,5333,2661,1536,4637,6801,5164,545,1816,3246,1149,1323,
    -2222,-3338,-2101,-434,-53,304,-159,-3884,-7772,-5661,-5222,-4937,-3077,-4347,-5647,-7236,
    -3570,-246,-1758,-710,1251,2922,2024,4545,2521,-3811,-2115,-202,-652,-3806,-7458,-5280,
    -4009,-198,903,1458,1787,3792,4198,2429,7560,8227,3903,4019,4599,4927,1801,-1410,
    -3285,-3106,-2743,-1159,927,-4497,-5140,-1444,-710,-6951,-8338,-3995,-4777,-3396,-526,-6367,
    -33,1956,-82,2251,4352,328,-1599,2183,2888,1734,3019,3173,-521,676,222,-1236,
    2227,299,-2628,-2652,-1980,888,-285,-2062,-4376,144,1289,-1502,202,-265,1661,995,
    -671,1497,5106,3811,5840,5367,371,4352,5661,5207,-67,1096,-990,-1256,3009,-676,
    -4903,-4028,-3111,-5821,-6893,-2367,-1657,-19,-690,2101,6695,4280,7487,6845,5048,5178,
    1927,-1574,-4106,-256,1304,-2599,-555,1212,-318,-4560,-2922,38,3004,1333,3763,5526,
    1135,961,-1323,2425,1594,-1386,2173,1280,-135,405,-1120,1280,3748,43,-787,-1806,
    -2222,-1487,-1816,-3352,-2236,-7927,-12376,-10024,-9270,-11695,-13144,-9304,-8797,-5884,787,1913,
    -1256,2565,5763,5173,7458,6811,3318,-1033,-2082,236,1420,1811,695,1434,3043,3840,
    5241,748,-1951,574,5676,3956,-845,352,-1739,-3884,-3362,-6599,-4739,-2681,-541,-3652,
    -4787,77,-913,-1449,-516,222,-280,135,1739,3555,666,3458,-82,-2111,-4367,-4347,
    -2135,-1444,-1526,-3971,-2594,-400,-1497,-1840,995,1975,3111,3893,3661,4024,1502,-758,
    3700,2483,-4681,-1149,1212,-1613,-1396,318,5048,4487,1632,-995,367,1434,2676,705,
    -1236,-4840,-4685,-3265,-9328,-4004,-3458,-4884,3130,2091,-816,3748,3173,3241,3280,-2734,
    -3492,-3840,-5541,-7512,-4043,-1038,-1391,-3357,-3893,2724,574,937,357,38,3811,1719,
    4318,4106,4700,2120,4526,937,-2415,541,173,-1082,-1743,-1816,-4231,-2507,-5603,-1753,
    2956,-256,1908,1599,3705,3502,3859,8048,3434,3342,-2681,-3753,-1685,-5270,-5806,-4241,
    -2724,-1806,-3714,-1927,-1202,-5222,-2135,0,-2328,-2473,-1695,149,-236,2120,3811,1067,
    -1613,449,-1410,-1265,2004,4120,3579,3444,7072,5236,6570,4164,2033,1333,-4661,-5753,
    -5304,-1338,739,-1434,2888,1966,637,-589,-154,4545,3106,-2826,-2458,1285,541,-1289,
    -1198,-956,1574,-362,613,4545,2314,4884,5434,3777,7014,5898,5932,5362,4130,8178,
    6811,1652,623,-729,-4816,-8014,-2396,-3584,-2294,-3710,-4048,-497,-1028,1309,3618,4884,
    6352,-473,-3111,787,4,-690,-4990,-3975,-1333,2115,1222,5275,2053,3826,3652,2420,
    2338,270,-449,-2990,-2681,-10763,-10265,-6342,-7555,-4492,-4014,2357,3927,-91,-724,3082,
    4111,5115,497,-5666,-1294,-4270,-3642,-888,-1140,2202,4971,2270,758,855,1323,1323,
    -362,-1990,1212,1183,5705,5806,400,1352,2241,-1067,-4371,-2898,1758,-77,1816,3212,
    3342,-3101,-6497,-5096,-6033,-5642,-5159,1173,3101,4299,8053,10019,8579,9101,5811,1086,
    -4574,-2526,-1816,-2236,-2115,-690,-2434,-1830,647,3922,7956,4932,6125,8371,7623,11623,
    7396,6256,9328,961,-758,-594,-5714,-5613,-5980,-7400,-7135,-4555,-3188,-2570,2888,1135,
    77,-2560,3144,1318,1096,5594,1855,-1304,-483,-1362,-2125,48,-1806,1975,1550,-719,
    5371,3821,1342,1545,-149,-270,-3130,-5599,-4091,-4623,-5405,-6541,-2748,-6275,-7429,362,
    -2352,2135,1497,4922,3763,-125,-328,-521,1434,4695,2893,4801,5217,3357,2777,1347,
    1787,1570,3652,1280,5647,3246,-2618,-144,-3657,-9787,-6144,-7314,-7623,-5468,-8444,-6362,
    -3193,-4072,516,1130,-1371,-2821,-77,217,-1676,352,314,-2550,-1048,473,-2888,-4990,
    -4285,-719,-3004,705,5265,6048,5705,6033,695,2821,2570,-1787,-38,-1739,-1483,-922,
    1454,-642,-2048,-1864,-2149,-48,-917,5077,4816,106,-280,-2280,-4565,-7169,-11106,-10458,
    -4362,-6937,-6473,-3178,-806,-5333,-5222,-1512,-666,3000,5710,2285,5632,5521,2463,4570,
    1917,-9,1444,202,-1748,135,1816,570,-487,1072,86,2980,-193,-3130,-2729,-5410,
    -2410,-2536,-4787,884,-3763,-2710,415,-4391,-594,-1913,-1091,-623,-1531,-154,-4574,-6106,
    -5342,-6062,-7207,-3376,-3816,1400,5536,2661,3623,3676,2497,2719,903,-1961,120,2048,
    5173,4415,-246,-1690,-1251,-1594,-86,845,1690,3241,-115,-753,1971,835,-864,-1053,
    -4,797,-1342,-1376,-2217,-3995,-5763,-4256,-3913,-3579,-1618,-1449,8053,5975,6449,5893,
    1579,3347,-1024,-2560,-1449,-4449,-6299,-5053,28,-4260,-4816,-1550,-391,4415,5526,3850,
    3671,4584,666,-884,2434,7289,2062,4661,-3367,-1381,77,-4570,-917,-3048,4758,5705,
    11608,12439,14695,12222,3835,5536,2990,1937,-637,-3309,-3164,-2444,-3497,-2888,-3062,1178,
    1376,-3671,-661,893,3193,3391,-1376,2782,1714,-1473,811,-3285,-7347,-5043,-4487,-7502,
    -3613,-3193,-5193,-4550,-2801,-1314,724,1304,-33,4830,7188,4420,2289,5328,2845,874,
    4270,-1555,2415,3632,1144,1057,1676,4309,2917,2792,2487,3739,6053,6367,4072,3647,
    3260,-637,-4028,115,-3019,-4106,-801,-1787,743,-2140,-5594,-922,236,1318,9,-9,
    1971,-3236,-4367,-1497,-560,-4299,-2840,-8623,-8386,-169,-3154,429,7425,5033,6782,5570,
    4304,5207,-299,647,3000,2729,2231,753,3028,2985,-357,-826,-1676,1541,864,5333,
    3376,96,3285,1106,589,-2463,2135,6628,3801,4859,2391,106,652,-289,1434,4444,
    4144,3541,5710,4149,2231,2458,-376,270,2285,333,-57,48,-3632,-4681,-1719,-2425,
    -3289,-3492,-2826,-5410,-2260,-2613,-2768,396,1285,2135,-1444,-5516,-6246,-7483,-10135,-8734,
    -6342,-7280,-2681,-555,2980,6681,6560,6599,2748,2207,3758,4545,5753,1695,-130,1478,
    -821,1985,1304,-67,1797,4821,5381,4183,2676,2618,3096,-1299,-4038,-429,-2758,-1917,
    -864,-6845,-9328,-4217,-3671,-2671,-4333,-6657,-3623,-2285,-700,-2811,884,4449,3024,6676,
    -77,637,-2473,-6516,-3855,-6420,2425,584,-1198,-2579,-9811,-8169,-2980,-661,2830,-1314,
    -1072,-367,483,2028,-652,2797,-652,3362,3178,-1067,1927,821,328,6386,6265,1589,
    7690,6743,5521,3367,2932,874,-1096,-1487,-1710,-772,-4231,-5782,-3884,-2086,-2652,1309,
    294,1681,3685,-140,-1623,1140,3251,1285,-2555,-6077,-4217,-8149,-4130,-4971,-8173,-9077,
    -7207,-4299,-6628,-1845,-1719,-748,2483,4178,2323,4048,6004,4149,1299,5434,3685,961,
    1265,1217,2434,1550,2734,-1835,-10120,-4961,-2671,-2222,-599,869,7164,5057,1053,932,
    -560,-4743,-492,-2719,-5342,-4082,-72,-2367,-4478,-5603,-6362,-342,1695,1850,1516,-53,
    -980,-304,-1661,-3280,-3710,-1000,-942,463,2048,1062,-1082,-2536,-3874,-4091,1579,2497,
    1835,-2618,-371,6560,4125,3318,-579,2454,7386,5666,2666,565,-594,-2019,-4816,-7647,
    -6739,-4478,-5502,-6521,-2507,-4531,-6169,1231,246,-2135,-2971,-2584,0,-1309,-2483,2367,
    -507,497,927,-2531,-1545,1202,2304,1091,1275,908,4212,1144,565,2526,-5111,-2908,
    -3574,-3995,4603,666,6434,5024,5323,8391,4695,6676,7652,3975,3618,797,-5917,-4879,
    -3458,-2082,-1594,-3009,-2657,101,1864,985,275,-618,2212,3937,1236,507,2367,2787,
    4275,589,-2526,-1304,-1265,-1202,48,618,2478,6299,1193,285,4323,8140,7265,4574,
    4888,6782,7652,5144,483,1903,6908,8270,3101,879,7478,4241,2333,1570,1188,-1135,
    -2739,3294,-1212,497,2801,-7033,-2763,1169,-3014,-5507,-4449,-6169,-6086,-2381,236,-1033,
    2449,4318,1410,333,-1908,-4376,-6299,-1869,-3570,-5492,-4966,-4806,-4574,-1840,-2560,917,
    -4106,-5845,-4801,-10164,-53,202,-5811,-2589,-2473,-5207,-6140,-2125,-4289,53,1869,2560,
    -173,1555,3429,5512,4164,1371,1333,-2342,5217,-429,-28,1478,6521,7647,1212,4106,
    5468,1599,2289,1033,48,3207,-2608,-3458,-4536,-1439,2270,-1811,-2874,2570,6246,4806,
    3386,2270,-173,-4560,-6386,-2260,-821,-5028,579,2792,2946,2531,-2415,1381,173,-1531,
    2985,6657,3951,7193,7492,2932,3057,-1347,6024,5014,801,-9,3125,106,2009,4309,
    -1328,4782,5835,3333,2062,2338,3111,-1135,-1942,-531,1734,1545,4642,2463,1507,-400,
    -2473,1217,-154,971,5647,1956,1115,5082,3661,-893,-4149,-4531,-5966,-7067,-9347,-82,
    -2396,-6028,-4908,-2024,-43,178,-5400,-386,-439,-1763,483,4014,9729,241,140,-512,
    -3966,-1826,-1942,-6338,-3014,-3028,-7362,-3275,1154,-5589,-4661,1681,391,-1951,570,217,
    -3855,193,903,1159,-1067,2294,6342,3888,3710,2101,67,-265,-1444,-2555,-3661,-671,
    -1763,-710,-473,-922,-3695,-7265,-3449,-1768,-2898,241,1173,-309,1565,2541,-2241,-2526,
    -560,-1429,-1309,62,-1893,-2826,405,-4289,2149,637,-4164,-4468,-2492,-1661,5149,666,
    -1830,2434,-217,2714,4154,1913,-106,-3024,-2888,628,458,-3420,-1227,-2410,-241,1077,
    869,1772,4835,12125,8188,8449,7381,3289,-1367,-3270,-2917,-4637,-6830,-6362,-5323,-415,
    3594,3159,3913,9599,6681,2367,-1657,-3149,584,2396,-3178,-4768,-8681,-7787,-6536,-6463,
    -5637,-8014,-3903,-806,270,763,4821,2449,2115,2516,-874,-483,-33,-2666,492,-1009,
    -4096,-2685,-3444,-5125,-1942,-1690,483,3801,3241,5304,3806,1434,3821,-966,-1613,2285,
    434,420,-3768,-1903,-1971,-5405,-3729,-4869,-2710,-2637,-2855,-1661,-483,-4405,-1705,1801,
    2169,3859,-1690,-1700,91,2821,-1425,-3280,-3410,-1763,681,-3772,-3990,1555,4072,1632,
    4473,5478,3719,-1550,-4405,-3318,256,826,-5579,-492,-1014,1657,1028,3903,2922,3463,
    705,-3502,2159,3859,1787,1647,4473,4381,3289,1072,2545,-545,415,-714,2338,3545,
    1990,-420,492,4855,5951,5154,-512,4473,4584,637,4338,-1579,1144,3855,3439,4140,
    3434,2198,-1299,-2661,-2541,-2188,-879,2768,4690,-2835,2072,3661,608,5966,2990,-3888,
    265,4062,1434,-3971,-4299,-4004,-7347,-4415,-3492,-4821,-2381,-613,1285,3536,942,2937,
    342,-270,53,-951,-338,-4111,-4714,-1956,-2695,1318,-497,-806,3516,1507,-946,2695,
    2884,352,1449,-2739,-2724,-507,-294,1101,-956,-2231,-3864,-1130,4429,1420,-2507,2362,
    1618,1077,2545,4695,6376,4449,4000,3705,5685,6256,2574,1120,3483,2570,-2710,-3922,
    -4115,-2985,-4603,-1975,-357,309,130,-1294,38,-3164,2884,1241,217,2661,2594,3183,
    1599,1772,-53,1893,3893,801,1120,4198,937,-1096,1004,1318,3618,285,2545,5154,
    3584,-980,-120,1478,-695,-309,1202,3599,48,-2400,-705,-2222,-1913,3671,2724,1739,
    -3966,-5333,-5082,-7661,-5550,-4120,-2381,-1657,1328,-971,164,2536,821,2352,4739,1937,
    990,5536,5212,4304,3497,1357,-487,-579,-1599,-4618,-5241,-3917,-6777,-4980,-2821,-53,
    135,2231,5473,-323,-1149,-420,-294,0,-898,-4405,-714,-2376,-4144,521,-3777,-3835,
    -4502,-5212,-5217,-2917,1565,1314,1463,1888,6048,4067,2531,2019,2299,1342,-3096,-376,
    -5038,-5314,-4338,-4091,-5739,-2352,-3695,-6681,-246,-1618,-1410,942,-1463,-1492,3671,1975,
    -3019,2135,3850,-3019,280,3439,6256,5028,7125,8338,1497,2570,1550,-3719,-2864,1101,
    2415,-1570,-521,-5347,-11739,-6159,-7584,-4787,-3642,-3333,-2019,-3260,-2550,4,-1275,-2908,
    463,1710,2260,613,1913,1014,1758,855,-565,-2434,-4130,-2425,570,-2371,-2038,2304,
    -599,-111,1961,5772,6758,4227,5603,7990,3758,-1106,-178,-246,-2289,-599,913,-1995,
    -7946,-3352,-275,-1879,4086,2714,1951,5806,2652,2570,4386,3734,-1555,-3714,-3270,-5951,
    -2275,-4642,-4845,-2386,-1096,2478,2111,-637,-483,-381,-2652,-275,-782,1458,2917,140,
    -1850,-2033,-937,-212,-3067,-2347,-2608,-5212,913,-2198,-3879,-1314,-434,-1454,-1961,3642,
    5628,5560,5724,-1048,6927,8077,444,-304,-657,3497,5574,3690,-4135,-1990,-2497,-5594,
    -5449,-12227,-10067,-4164,-5019,-6270,-7091,-2845,-1231,705,5425,3400,1961,4178,1091,1613,
    -3376,-6144,-1371,-5415,-8222,-5048,-4628,-4173,-893,2004,2256,2323,1797,2681,9613,9386,
    9019,8574,9574,6671,4777,4304,231,966,91,-3980,-3550,-294,-1342,-2898,202,2120,
    -743,-1478,-995,-4275,-2806,2541,811,5376,7623,6917,3584,2429,2826,-4859,-1743,3748,
    48,-96,2951,1637,5613,6386,3347,4082,4512,4946,3942,1956,893,1449,-545,130,
    -2178,-4927,-5212,-7367,-5111,-2314,-3275,-4526,-1463,666,338,3623,7144,4541,3222,2700,
    309,-2652,-415,-2864,-3937,-743,-1526,328,1086,1859,2550,-289,-304,603,-2202,-3086,
    -3560,-328,-5067,-6676,-7082,-8946,-6647,-5719,-410,-4028,-1449,4468,2806,4946,6024,1468,
    -1975,-1183,-2410,-6260,-3120,120,-1198,3681,3613,4864,5188,4362,6367,4352,3434,3111,
    869,-2570,-1222,-1458,-2980,3637,1367,420,3565,1004,5458,7014,3913,4734,2154,-2144,
    -3019,-6792,-3966,-5879,-7565,801,632,-2743,3975,8613,10111,6352,4309,3946,-2835,1908,
    2990,-4314,-2222,-5454,-10710,-4637,3289,7603,10647,12193,10057,9149,8589,4265,4570,4101,
    2043,270,2526,1125,-2280,-14,-3603,-3647,-5193,-4396,-3236,-3516,-82,-222,96,2748,
    -1724,-231,-801,-1444,-4898,-2690,-2159,-4265,-5473,-3318,1429,-38,7826,7748,5009,-864,
    -753,-826,-5618,-6415,-2512,-4478,-6420,-3855,-3468,-1536,-4758,-4772,-391,-1855,1053,4400,
    7628,6990,4309,5671,637,-1971,-3169,-6574,-2628,-2782,-3599,-487,1246,4198,3874,6009,
    7719,4101,3753,-1632,-7637,-5874,-5275,-10434,-7212,-2473,-4144,-4608,-5231,-6062,-6758,-4101,
    -5246,-2082,-1000,1333,-285,1265,-545,-3429,1806,2169,-1917,-570,-2531,-1038,4217,8777,
    8439,6700,10101,7434,3879,2096,-101,-3149,-888,-2333,-449,-1922,-2497,-1004,-1657,-4101,
    -3971,-497,-2333,-3555,4053,4584,2980,4531,5149,-714,1927,5140,-429,-2666,-4937,-6217,
    -7734,-7685,-6241,-6299,-9159,-3951,4942,9405,11357,13125,3951,1536,3256,560,-82,-2898,
    -1140,-826,-995,-608,-661,502,-3806,-734,3545,966,2173,3067,-782,-1212,-1323,-1821,
    -1632,-5893,-7425,-8009,-5410,-1816,-4362,-4555,-4212,-6864,-5695,-256,-3787,-1768,260,-3009,
    82,-3444,-4676,1057,3391,-1193,140,2917,4227,3449,3618,3666,3937,4212,-1314,101,
    -4024,1183,3057,-700,-613,-3603,2198,3719,4357,1400,3705,4347,-695,-1913,-2246,-3927,
    -603,-850,-6241,-6637,-7550,-8487,-3328,-3193,1212,1565,3270,7864,4555,1574,483,-1188,
    -4483,-2415,-6903,-3748,-2898,-5526,-7439,-5159,-2574,507,603,3091,7980,5362,5014,5371,
    4879,2251,1666,2763,-1207,3000,2367,-2869,-594,-1652,-1903,-2632,-2140,1884,5995,5265,
    8202,9917,7198,6507,6115,4478,4314,2024,3468,4009,3086,3371,6140,6280,-19,-700,
    -3386,-2497,1541,-473,-3637,-787,1091,1661,-429,-1420,1739,-1207,-318,-4038,-5913,-3111,
    -2917,-5362,-7536,-7096,-4405,884,-1120,2975,5724,608,3690,53,758,2265,-2294,-811,
    2652,4971,4140,6671,5318,6565,6574,2429,3618,4816,7367,2072,-14,1391,1608,4560,
    1971,-3294,-8333,-7338,-10768,-5855,-6289,-6265,-4280,-5352,-2483,-3323,-2826,256,681,241,
    -3458,584,3545,-710,613,-3144,1714,2173,376,7294,10574,7705,7265,473,-2961,-2705,
    -1898,1908,1632,6323,7193,3144,4024,1647,-724,-1608,-2932,-2632,-3314,-729,-405,-2304,
    -1439,-3922,-2227,-3478,-101,1497,1439,4024,753,4077,3270,4516,8101,4917,3328,4241,
    4671,6183,9521,8966,3154,2140,352,-1347,2705,159,-4386,-3193,-7314,-3826,-1570,-2637,
    -1159,-2763,-4545,-5434,-3956,-2961,-1574,-1082,-5845,-10980,-9188,-4652,-6560,-4801,-1357,1666,
    5811,8434,13246,8492,6830,2734,-1550,-1454,-657,140,62,-4574,-5425,-2231,-961,1241,
    -2439,-1314,-275,-1797,1850,-1053,-5111,-2043,-4140,-6826,-5236,-2188,159,-695,-1251,-1463,
    -763,1874,541,-893,1507,-681,-5444,-6439,-4072,-2893,-1908,2371,1429,5787,4922,3159,
    4502,4801,4618,4072,5009,2188,1352,-4072,-5956,-4265,-5512,-3434,-893,-821,-3864,-4053,
    -932,-2265,-2077,-3942,-2371,1429,328,439,7217,5043,7956,10077,6004,7019,2898,4579,
    5386,2613,1821,-1449,405,-381,169,3637,241,-1685,-3690,-227,1135,-647,-82,748,
    478,198,-2183,-256,-1289,-4565,-4893,-1724,-1826,-6275,-2256,-53,-3338,-492,4033,1323,
    4231,1729,2666,4497,-777,3082,2062,1048,2685,1879,-304,565,1144,-541,-521,-787,
    -1971,-2811,-5352,-5777,-4207,-5734,-5405,-5826,-3251,-3951,-5410,72,-782,-3743,-1599,-821,
    1309,1014,961,1951,-642,3096,2173,-3425,-1236,-2695,-4024,2009,1144,202,2053,1753,
    328,1864,2396,231,3502,1309,1700,1125,-2739,-2043,-3149,-6024,-5376,48,-4425,-3101,
    1024,-5618,-3144,-1106,-1338,-396,-690,120,-2275,-3333,-5879,-5183,-4454,-2458,724,-4227,
    -3169,-685,951,111,5768,4415,328,-265,-2888,-927,-4371,-4062,-5772,1140,763,-5473,
    -4033,-4323,-96,3806,4483,5826,10971,9028,6507,975,898,3840,-1502,966,-2995,-5120,
    -1574,-4719,-5038,-9574,-3009,-1347,1371,5990,3425,3879,2521,3719,1676,4676,-956,202,
    4338,1772,1309,463,1801,4782,1357,-4062,-4550,-77,-1202,-2014,86,-1410,584,3391,
    3270,4400,3908,3739,4816,3565,3454,323,1429,4222,-120,1512,2990,-1198,2246,5806,
    5294,1942,5111,5908,2816,1289,-193,420,1782,1280,1758,1159,-695,91,-884,-2570,
    -2439,-4183,-574,2623,3473,884,1608,2917,-1985,-2507,-140,4545,1946,-1072,1053,2584,
    3990,-304,-772,-5381,-6913,-3898,-3811,-3149,-2314,2884,1154,-1700,-1507,-231,-357,1516,
    1850,-3062,-1739,101,-3599,-2275,-1826,-1086,-3241,-5115,-2275,164,3405,2241,1217,-2425,
    -3062,-3541,-884,2942,410,1062,1859,4690,3338,1975,1690,1062,2082,3077,2937,6642,
    -304,-2599,-2429,-3473,-2154,-405,-1270,1444,458,-594,946,-347,3966,1405,1628,1787,
    -246,-1777,1014,-3265,-3275,-3937,806,-1444,-4314,-222,-879,3739,6845,1231,729,-613,
    -1830,1270,2497,5753,2743,3265,3425,3724,2082,-1850,173,-202,-1381,-1879,-2352,-777,
    260,-1299,710,1342,1487,-323,-33,-1270,1782,6149,695,777,-801,-159,231,2855,
    3763,1922,2743,5927,5657,4681,-391,-1420,-3106,-4425,-3241,-2024,-5420,-6545,-1299,-6033,
    -6884,-2985,-169,710,2381,1033,2835,1971,777,2541,5792,3057,-3053,347,-2246,-3550,
    -893,-1545,830,-265,-386,-1700,-1917,-1579,-5144,-632,492,-1425,1285,2449,1603,-1826,
    -2811,-1855,-2671,1541,3806,2555,6932,6149,-135,-1792,429,2328,-3386,-5685,-2893,-5874,
    -5033,-3478,-4487,-2763,-1202,405,3516,3072,5144,7714,8057,6690,6396,8362,5531,4236,
    4,-1454,-3579,-3033,-5198,-9874,-5782,-3961,-4541,-4410,-3951,-1096,-130,2618,1367,1632,
    1623,-2183,-1256,-8618,-8246,-6555,-8676,-9198,-4961,-2922,-4285,-1908,-2555,-14,4705,5830,
    2966,2371,5729,7710,5376,1082,2072,1855,555,579,-719,-3028,-5478,-4806,-3560,-3550,
    -4690,-1420,2695,-1077,-1903,-700,1057,-869,-1642,-3454,-3386,-386,-3410,-3521,-5753,-5661,
    -2140,96,1434,-2183,4425,7347,4454,3541,-1777,-2541,-4487,512,-1724,-1371,-391,-4367,
    -3101,-1545,-3898,-1719,318,-1038,-1859,3299,6246,3637,1971,884,3207,2048,-768,-1251,
    -3439,2193,5840,2845,2009,96,1714,3038,-1536,-2913,-1666,-2531,265,2661,1676,-188,
    -458,439,-2632,-4275,-130,4086,2338,-1913,-2265,-4077,-2217,-2371,1874,-2927,-4966,-4033,
    -2777,-570,299,144,429,169,1173,1845,420,4908,3154,3338,48,-2439,-468,-1429,
    1367,637,2072,2154,1178,4386,3555,3661,2502,2623,3531,748,-763,-792,864,1869,
    724,874,246,-396,2473,4314,2444,1391,2589,1647,1521,671,-391,1521,-91,1729,
    2512,695,4183,5782,4690,2357,4787,5801,2830,1193,-1743,570,-792,2072,2951,-2951,
    -3797,2280,1777,946,-3676,-6082,-2294,-1328,1468,642,-2628,1657,106,-739,-2202,-2714,
    4217,3246,-3922,-3371,4,-1154,-676,-241,91,-3884,-3772,-2400,-2376,-1251,-710,-2845,
    -2227,-299,1690,574,1400,-265,-304,270,2719,3845,-942,801,1768,53,-478,937,
    2178,285,603,695,2502,5927,5386,2753,3449,1811,1487,-502,657,3183,-2140,-4,
    -628,-2405,-1613,-2391,-4516,-270,748,-1594,3628,4091,2695,835,-2376,-1487,-927,-782,
    -1381,183,5917,-1739,-3811,-913,9,1178,-400,1516,2024,985,9,1236,7111,7352,
    3884,2207,1758,1014,1096,-565,-2125,1415,1444,5729,4541,1628,-2700,193,-357,-3004,
    -714,-536,1714,2526,-1280,-2710,338,-1241,-2400,-1251,-1173,637,3304,3236,-2444,-2048,
    -53,-3028,1729,3705,-1053,-1516,-487,-2830,-888,-2531,-4787,-3144,-1265,-816,1101,4028,
    2816,1067,1328,4888,5154,-2328,-2917,-2251,-2971,130,1028,-458,-850,236,-352,-1724,
    -3376,-3753,-7589,-8618,-4589,-2545,-2038,-1246,-666,-2362,-3473,-1434,251,2299,1101,309,
    2043,2202,3879,-429,-2956,-3062,-3536,1038,541,-1207,2961,545,169,1164,671,140,
    2589,3246,2565,2106,3420,6719,5772,309,-1492,159,2922,4391,2434,231,-4579,-5821,
    -4859,-6985,-6671,-4096,-4391,-4729,328,5681,2594,1908,2975,3106,4623,5729,1555,2304,
    -2212,-3227,362,357,-980,-4111,-62,-2014,-4024,-3299,-3043,-3212,-1888,-294,405,1777,
    -1714,-2608,-1879,-1584,-3463,-507,3942,3816,3613,3550,2280,-1038,-1294,-574,77,478,
    1251,4367,3357,-265,-797,531,-714,1458,-541,-3714,-6942,-5555,-2821,-4516,-5342,-5975,
    -1739,115,-4922,-8671,-5584,-3207,-4685,-7217,-2333,-1946,-483,1106,2299,4565,140,-1463,
    657,2859,-425,-1845,3396,2516,-1410,2396,5792,-193,-492,0,2405,5536,3227,115,
    -86,2869,4347,4,-2618,-516,-1019,-1285,-2425,-3724,-3318,-2594,-1777,-53,222,2285,
    927,-3135,101,1014,1082,-1763,-2454,845,-2821,-2748,-4125,-1183,2487,913,729,309,
    1497,1149,425,2149,2676,386,-164,-526,-19,1768,2391,1101,-830,-5888,-8289,-4801,
    -4309,-5285,-3816,589,3632,4917,4222,4415,7270,9652,8942,9628,7082,4270,1961,-120,
    -3149,-4212,-4033,-3855,-570,-2367,-3294,-792,-951,415,-487,2217,3888,2096,951,-1342,
    -1169,-1265,-1285,-5251,-4642,-1236,690,4086,5835,4106,1729,-869,-497,-1647,584,4570,
    -1797,-106,560,-265,-241,-4328,-2864,-1927,1599,1497,-1149,3091,5743,3449,3236,2666,
    3429,2193,-265,-623,101,830,-2483,-1217,2594,-251,1004,-1106,-3560,-3541,-4850,-5739,
    -5599,-4758,-2468,-14,-236,1739,3898,4932,3777,4347,1362,-661,2434,1468,391,888,
    -2405,19,1367,-1806,1420,1768,1768,2135,1507,62,893,2855,2647,7270,4318,1072,
    3038,1893,487,-2048,-1072,4391,5487,4212,0,-647,-57,1739,2159,-603,-1975,-2492,
    -1468,-3193,-2806,101,570,-333,2483,5415,6806,7077,4207,1294,-1323,-294,623,2285,
    3710,4405,4855,2439,1787,-1483,-2033,-2628,-2405,-3710,-5256,-1816,-1932,-2975,-3454,-3125,
    -743,-1584,-1729,-1840,-1714,2661,1826,-2140,-2381,-1956,-1188,-1541,-768,400,893,2028,
    2164,6724,3198,893,1091,-3502,2526,4275,922,-1864,-1468,1772,1859,-748,-1111,-347,
    -4202,-5352,-4101,-1971,-2743,-5685,-6207,-4241,-3782,-5449,-990,-971,-2623,-787,1463,5096,
    1705,1338,768,-2917,-3246,1772,3057,-826,-526,-1318,3502,6251,4797,4096,2120,2458,
    4241,2864,2352,2594,1879,-1835,-2053,-2024,-2444,38,-1038,101,-743,-821,-1212,1091,
    898,657,1072,-1971,-1743,-2555,-2830,48,-1483,-120,106,-3072,-2478,-3628,198,2164,
    2202,-72,-487,149,1497,3502,2338,2695,43,280,-613,-1386,-2154,-371,-2285,-4043,
    903,5125,6777,3787,4942,1280,2256,5062,5169,6971,4473,-391,-4289,-3946,-7502,-9570,
    -9222,-6342,-2439,-2072,-1342,-739,-840,-1028,1545,4917,6057,2333,3768,-3811,-6975,-5347,
    -11724,-4212,-2381,-1801,-3318,-3724,-1937,-4294,-1594,1753,7014,6198,5405,-2458,-2743,-3304,
    -7449,-3111,-3888,246,2256,2309,1009,2004,545,-1608,579,429,-2777,-1584,-1458,-7468,
    -5603,1545,-3260,-309,-1743,-4028,-246,2072,5439,1845,2309,-1439,-2642,574,1371,2260,
    207,-1555,-806,975,-3144,-6811,-5173,-8101,-7835,-4043,-3690,-3376,-690,-338,2101,502,
    884,-3647,-4908,1623,4845,4362,3381,2144,5241,5671,4371,2198,-1386,2516,492,3463,
    5512,2666,-1468,-1231,2304,-91,-2927,-2647,-2975,-3840,1458,821,-1502,-1106,-347,1289,
    2231,1956,-3719,-2874,-2550,-2729,-352,-2869,-4632,-6164,-6381,-2647,-3038,-1516,-1913,-5681,
    -4884,-8004,-5067,2724,4743,8057,9884,8734,6014,8178,7763,4917,3652,-381,159,-521,
    -1661,652,1144,1439,1661,1763,-3884,-4758,-2874,1038,5338,5115,6033,5821,5971,1739,
    2188,-792,-6057,-9120,-5652,-3028,-2019,603,2106,4130,3676,3903,4270,4057,4057,4004,
    2140,3531,2164,2260,632,-1768,-2811,-2512,-212,-1555,1541,1265,2671,439,-3188,2386,
    381,-3086,-2787,-231,3260,2169,3086,4545,-1009,-869,2425,-9,-995,782,2357,82,
    1758,357,1159,-864,-4463,-1782,-714,681,-231,-570,2400,6932,4444,3599,3222,-507,
    198,-3879,-5425,-4772,-6603,-4444,-3246,-2057,-1719,-77,-386,1468,1729,2144,2676,-2009,
    -2531,1463,4937,4729,5560,7333,1927,1632,1367,-956,1323,2371,3323,1314,-1806,-2647,
    -2256,-347,1599,62,-1671,-642,1516,-2429,-4729,-4019,-4439,-1777,1236,3164,-1033,-1864,
    1898,1729,2869,2357,4202,4685,5777,4700,560,-1111,-1420,-2845,-4096,-6028,-6516,-3560,
    -3666,-888,1951,743,-961,-396,811,1995,2685,4246,1304,-700,-280,-2231,-1275,-2381,
    -2594,-1057,-1434,-1782,-2048,-2294,-3787,-1318,-1207,-371,-521,-2830,-1797,-1995,357,2183,
    913,2724,1512,463,5376,3681,3594,2497,1149,483,483,-2014,-2521,-2671,-6294,-7188,
    -6386,-6207,-6521,-1241,265,1550,5207,3512,3227,4951,2352,2396,3642,2241,-898,-1903,
    -1082,-1574,-1753,1381,1516,-1555,840,1840,473,2768,4425,3149,3028,3850,2811,-38,
    661,-2483,-1410,1028,-1048,2202,-458,1338,729,415,-705,-1323,2661,-797,-280,2347,
    342,-314,1681,772,1420,1541,1367,-1685,-3338,-3792,-1932,-1231,-763,2144,-2024,-4251,
    -3492,-1516,-1458,-1400,1338,3555,5570,2318,-14,-1342,-840,-2884,-6579,-4869,-2314,-2507,
    -2217,-4657,-4077,-864,67,1859,2251,995,4082,5661,3154,5149,714,-275,-1826,-2526,
    980,2652,405,2371,3352,1120,550,212,-2140,-512,3265,2690,-2642,-1739,-256,-1400,
    463,135,946,-521,898,-260,-2652,-3864,-4062,-1516,-2782,-3946,-3111,-6318,-4589,-5599,
    -3772,-3521,-6922,-5840,-4115,-4193,-5473,-724,-545,-478,4227,1004,-536,-1193,840,1439,
    1685,2149,-77,-376,1454,3468,2077,2874,4178,6024,4874,3826,1574,-2434,-2067,-5661,
    -6961,-6410,-5681,-2753,-1410,-328,-352,787,2531,4294,2299,4164,2270,2961,1299,-2922,
    1492,-2024,-2845,-4594,-4927,-3782,-5937,-2256,-1724,-173,-2217,-927,1159,-207,-739,1086,
    1265,1652,1342,-212,-19,-1700,-144,-2623,-4285,-4231,-4246,-1062,-386,-1642,-2082,-2115,
    4536,3888,685,3227,1845,2391,1217,4062,772,-4173,294,-1729,-1975,-2101,-1942,-1908,
    -3516,72,-946,-4067,-2492,-1111,-4613,-1077,903,1560,3328,275,1299,1241,1748,-410,
    -888,-130,1154,-468,-1516,-1038,507,1681,-884,1053,4362,6753,9231,9333,6864,7521,
    5618,2236,1652,-536,-4381,-6772,-6801,-4106,-990,-1835,473,-4,859,1294,-1202,-763,
    -144,-719,-555,1719,2057,3975,4603,4932,3700,801,-318,536,2826,2000,1777,1338,
    4463,4038,1555,2275,980,1579,2188,3120,483,1328,3314,6826,4903,4082,7652,3178,
    2338,-1265,-2038,1763,-2545,-1811,-5357,-2507,1536,-1806,-647,-2647,2478,-927,-3830,-1077,
    -289,2425,-623,4,-2884,-3144,-1289,-135,1154,415,2251,3652,3821,3062,4637,5024,
    420,270,3024,1454,1884,642,1053,1584,850,-3589,-7608,-2739,-845,-753,2613,2855,
    1487,217,1212,14,-2487,-2173,-2956,38,1169,4666,2425,425,3512,1671,2830,-299,
    91,1676,2193,2227,4062,3724,-2072,-806,835,-1521,-2420,-4115,-763,-3338,-3062,-2333,
    -4869,-879,-1739,120,241,787,1241,-280,-3057,-5758,-6053,-6487,-5193,-4101,-2574,531,
    961,-1004,391,-53,-178,898,386,2710,2207,2169,3280,2236,821,-318,2256,971,
    579,-937,-1473,-2299,-4178,-1386,-1048,-1251,-2966,-1859,-1497,516,2265,1212,2439,4763,
    2130,492,-2367,53,671,-2541,28,1082,652,487,130,570,690,2420,5507,1000,
    -96,1111,-1241,4,1231,-1183,-1661,-2468,-2985,-893,-971,1652,1739,1082,-792,-826,
    850,-2454,-594,-1202,-4130,-7816,-5251,77,-3483,-1560,1086,1434,4743,3062,2386,4270,
    1198,-62,2666,5314,1285,2458,1381,-3811,980,-2714,-913,560,-2753,-236,405,-1024,
    -285,1787,1033,-1613,1270,2227,-2352,-2381,-2657,-5893,-3241,-5599,-8004,-5072,-5806,-4309,
    -2594,-956,782,2975,1768,1637,1772,966,3743,3304,1763,3115,2541,-2376,-2512,-2425,
    -2077,531,-579,1570,3512,2154,3106,676,-1352,-449,-439,-1618,-3661,-4371,-4806,-6618,
    -4487,-714,-1584,-1347,1700,314,202,2840,661,24,154,2091,111,400,1628,-2850,
    -2743,-1033,-4492,-4526,-705,1966,227,1000,2536,2990,782,-917,1362,-72,-2333,-5357,
    -6193,-4985,-6053,-3333,-594,1473,1352,236,3864,2579,1685,-555,-2806,-1053,-937,429,
    1318,1652,1821,971,1570,1671,884,2990,1125,-502,1067,2884,2608,826,434,729,
    246,1367,256,-1468,-487,-1415,-1859,-2033,1362,1062,-144,966,574,1777,1922,932,
    -521,-2555,275,-884,-2415,77,536,1647,3748,3062,4086,3835,2222,1690,154,-1961,
    -1980,-2236,-2777,-275,420,352,-917,-4260,-2700,-3637,-5507,-4642,-676,1632,-1178,-1241,
    207,478,217,1082,-671,-1444,-396,-2772,-3869,-3149,-550,1318,1502,2985,3275,5473,
    5487,7164,9816,5777,4859,2589,3086,4318,454,1275,-671,-2115,-2787,-3961,-2492,-1265,
    -2458,-1763,-2043,-3777,-2792,-294,-2101,-3792,-3270,-2183,-545,-173,2642,1753,-1758,-589,
    1362,1507,3159,2280,4574,8710,5826,4198,3275,1772,1149,-826,-2512,-1671,-2400,971,
    599,-391,-86,487,-526,-2033,-2671,-550,4227,3922,1811,2714,2840,628,1483,-193,
    -743,-1357,666,-173,-2574,-2425,-67,-1314,-2009,884,2685,1681,3463,3927,748,1565,
    -545,256,-270,2004,2531,2521,3125,-212,-82,-1371,-3632,-5864,-3893,-603,241,-198,
    193,1202,1821,-173,550,-792,-1714,-2038,-4120,-2492,-3743,-1980,1772,3632,1009,-5458,
    -3352,-3463,-2787,270,2000,4942,4758,6956,7028,3864,879,-1743,-1990,-159,-2874,-2236,
    -318,-323,-391,618,1782,-917,2149,951,-91,-685,-3198,-3333,-1695,-1642,951,5280,
    1724,695,888,-623,-1826,-4835,-3140,-1570,-2835,-2913,-2830,-1357,304,2850,3048,-28,
    -1120,2014,1840,3314,3724,3140,2811,1946,386,-536,-2995,-2294,-1917,-2492,-3410,-3454,
    -2714,-5913,-7140,-3850,739,3671,2917,3140,4671,1521,1072,2497,1946,4009,7570,6473,
    3917,1821,806,-463,-2439,-4521,-5000,-2420,-3821,-3859,-1526,-521,1652,-956,-173,545,
    -570,-2207,-1154,473,-3903,-4256,-256,1183,2048,3231,2386,318,-256,1048,463,2376,
    4144,1425,536,-555,-2434,-2516,-1478,-4487,-2270,-246,-690,1526,2415,3275,695,-376,
    1410,246,-140,169,-917,2492,743,555,386,-2995,-2449,-4801,-3608,-1565,-516,2280,
    661,-3772,-1961,-1632,-125,2526,3014,2888,-1246,-1922,-1212,-1787,-1700,-265,-1033,-14,
    1917,3632,4507,3632,3086,3913,2323,3797,4666,2777,4183,3164,3541,2628,-415,-1855,
    -1376,-1386,-2323,-5710,-5869,-5159,-6879,-6840,-4111,-2140,-24,178,-1207,391,-1120,-285,
    246,-2289,-2314,-4289,-4579,-903,169,3164,3502,3386,3840,2169,-618,-1328,-140,38,
    913,541,280,67,2212,3570,507,1724,77,-927,-1178,-256,-2053,-1188,1193,-4478,
    -2642,-6478,-7193,-3927,-2236,202,-1801,-1845,-3352,-3198,-24,-222,-1946,-3367,-3478,-3077,
    -2202,-1961,-3193,227,-908,-2309,-652,-1743,-840,-985,584,-425,-864,-3512,-3739,-3048,
    -4555,-3507,-2695,-1439,473,1120,1850,4260,2961,2772,1439,-710,304,-1512,-2289,2879,
    1657,-333,1449,-869,82,-1159,-3671,1787,2826,1497,792,9,2937,6236,3811,3797,
    2869,1318,4265,2333,478,792,1492,2038,-647,-1275,942,434,-2120,-3608,-550,-1555,
    -3251,-3251,-299,888,178,613,777,2632,-405,666,2676,1884,2835,855,695,618,
    -463,1342,5956,5057,3473,3758,1913,719,-14,-454,-898,323,439,-2913,-1628,-1048,
    -4734,-6579,-6787,-6154,-6734,-1425,-420,-154,2178,937,-434,724,-487,1613,922,-1603,
    420,2748,2140,5937,5797,5352,5289,3599,3608,-473,77,-1009,618,521,1077,28,
    -1086,-1323,-2111,-5526,-3628,-4574,-6193,-2980,-1193,3048,3376,4251,2231,2140,3753,758,
    241,-859,1130,217,-1144,642,768,1415,1304,2275,1043,347,642,-183,3091,4140,
    2125,3038,6251,4821,5091,3990,1975,1613,763,2028,-1048,-3753,-4724,-1705,497,5719,
    3545,3299,2193,-1400,473,-1888,-3903,-2072,-1628,-4072,-3584,-3710,-4309,-4309,-5942,-3956,
    -2734,-2439,1454,2816,3077,3251,3753,4024,4323,4613,5425,3826,946,2144,1444,2057,
    2280,333,-2579,-531,-9,-1521,1429,932,492,-1173,-67,-1487,-2695,-1647,-719,-3096,
    -2777,-1371,681,1729,2946,-980,352,2859,816,-1048,-4449,1086,855,1304,1550,-1797,
    -2053,-4657,-4840,-2946,-1879,-67,-541,1449,5589,5642,3516,2309,314,-1584,-1647,-2367,
    -241,1280,-1864,72,-2304,-3512,314,705,386,483,-149,251,314,-217,-1425,149,
    -681,-1826,-1314,318,-1869,-2623,-903,-1347,-502,270,458,-3347,-3797,-1082,-1507,-318,
    2975,3391,2478,734,4280,3768,1154,9,-956,1342,386,-772,-1753,-961,2705,-502,
    1328,2913,1884,3449,4676,2618,-869,-2342,-3487,-4260,-2647,-5125,-6285,-352,386,835,
    -3193,-995,-2599,-1922,-1396,-4096,1207,-2410,-3434,-1787,9,-1033,-1062,-1236,-1241,434,
    2251,2903,1000,-227,-1086,-57,-449,-338,3753,1502,-536,2251,1618,2033,77,1169,
    2772,2855,3801,3391,106,1855,1908,1971,5497,3140,3560,2125,840,695,2942,792,
    -2299,-1772,-5159,-4028,-3275,-3009,-4400,-3681,-5415,-6637,-5067,-4961,-4000,-2188,-1502,-3584,
    -1811,405,-3966,-4560,-2521,-2574,-565,86,-1792,-758,3091,1942,-144,3289,4637,1913,
    2763,2724,2884,2019,3086,821,135,24,77,-1690,-1164,1173,1425,-536,1623,2217,
    -260,739,-217,-1884,-1681,-888,-4985,-4531,-5975,-5710,-4086,-2169,-2241,-1821,-1705,-2265,
    -2681,-763,376,-86,3570,3033,3294,4183,4019,1507,-1391,333,-444,-951,565,212,
    -772,314,-1207,-347,-275,-1164,-333,-2140,-3183,-3304,-3739,-2140,-2869,-5425,-2594,-1202,
    3425,3299,1657,4202,4434,5420,6922,5903,3342,5613,3869,1536,2869,3497,4038,1154,
    1657,516,1386,4227,1173,164,19,-995,178,-1835,-4908,-3937,-1753,1270,425,-1792,
    -3019,-2231,-2647,-3700,-3125,-3256,705,797,381,2352,3352,2806,-690,-599,1386,-1642,
    -1516,700,942,2584,874,-371,-951,-381,1555,2198,913,1101,724,-1937,-560,-3975,
    -241,1652,-1352,77,-2618,-2478,-2342,-3115,-3676,-3140,-3618,-3140,-3676,-1425,-700,-454,
    -1845,-2207,-2062,-3227,-4140,-3840,-2521,-193,2270,2574,3304,3222,2666,1497,898,903,
    256,386,2811,2149,2913,743,2835,1743,690,3212,961,-1120,-1758,-1811,-623,-1632,
    -3217,33,-434,1014,2946,4280,5072,4657,2410,1106,4995,3898,3816,4835,3120,299,
    478,2178,2338,1096,1400,1077,1444,-198,-478,3091,2956,5560,7260,8207,4410,1193,
    -2555,-3647,-3043,-3942,-3657,-3294,-2565,-3159,-4381,-3990,-2574,-2768,-2995,-1004,893,2550,
    3719,2942,4801,3951,4487,8599,5594,5502,4748,2106,1710,130,-38,-2951,-1125,1425,
    801,1318,2053,-188,48,1835,309,-2917,-2579,-468,-144,67,705,-1502,-2729,-1734,
    -449,-2492,-2685,-1589,-2323,140,-753,-806,-2096,-3275,-4381,-371,985,1922,1371,-613,
    1516,-4120,-4024,-6178,-6840,-3265,-2106,-1937,-3183,-2603,-3502,-777,657,2893,5009,3985,
    1671,-1700,-3570,-1579,-1502,-1826,-2579,1884,1468,-1811,-2371,-6932,-8236,-4884,-845,-2705,
    188,676,840,516,-106,2347,2869,1589,2140,3545,4251,1671,1599,2980,1951,1449,
    -874,-3217,-4449,-5816,-4937,-2806,367,1521,531,956,1613,1850,231,1318,874,-1144,
    -859,2671,3285,-492,-1342,-1067,-1545,2526,628,-2125,-3362,-2246,-2541,-4956,-1975,-400,
    -473,352,2439,6942,5048,4135,4541,2173,1942,-594,2111,1623,990,2932,67,-483,
    2140,-280,-3019,-246,468,-1797,-937,410,3758,3106,1260,-101,-1946,-3169,-2014,1782,
    1125,-2623,1429,4763,782,-541,2632,1009,28,1946,743,-835,-2478,2043,985,1246,
    5304,2198,-1782,-743,-1705,-3352,-1888,570,130,-1275,1067,1125,-487,-2550,-3806,-3473,
    -2555,2053,-285,516,328,-888,-3053,-5647,-2845,-5009,-4855,-3082,-33,2130,3826,86,
    -1212,-3062,-4086,-4483,-1913,-1062,-169,-130,-3149,-3004,-2550,1758,-246,-2246,-1768,-198,
    3454,4091,5014,5574,3449,2019,-961,-526,632,-893,-1140,-72,1217,594,-1589,-782,
    -3033,-3265,246,-1057,-3985,-2826,-888,-845,-2468,-4864,-6328,-4772,-3009,-661,4623,4130,
    2840,4014,3299,2589,2053,1159,217,130,927,1782,3000,1198,1850,2507,2806,2357,
    1647,2695,3560,5265,6086,5647,3236,-1816,-4038,-7705,-9019,-7903,-8724,-7178,-3671,-3072,
    -2362,-3666,-6859,-6086,-6888,-3657,-1724,202,2434,2487,1792,2439,3995,5260,4772,3057,
    3714,3222,3217,6285,6169,5038,1376,2342,3028,2516,2516,309,2256,1502,289,-1874,
    -1594,-3314,-2864,666,-178,497,-1458,-3454,-4347,-4053,-3410,-6483,-5719,-6570,-6038,-4236,
    -2637,-1193,1376,2608,1647,1724,3415,5410,3946,3657,2792,4367,2396,2637,3913,845,
    270,-1275,3449,3458,2628,3309,1328,913,-2217,-1806,-3091,-1574,-2342,-1130,-198,-1314,
    299,-1758,-1304,-2429,-2207,-1169,-2241,-1275,913,-318,333,1183,1420,3386,2077,4048,
    3357,3371,4811,2710,135,-1285,-2956,-5521,-4130,-4396,-4048,-2637,-342,314,-164,-222,
    -603,1516,1971,1371,1579,908,-647,-3318,-3304,-2309,-4062,-3917,-4458,-5178,-2173,-1971,
    -43,2487,2850,5086,5695,6724,4893,5541,6454,5120,2792,1845,2908,5028,5898,4256,
    4202,2260,1623,3603,3000,2811,560,-1231,-864,-1086,-2299,-3256,-275,-3256,-3106,-2304,
    -2584,-4357,-4178,-690,173,-391,-3526,-4376,-2309,-1599,-3850,-2932,-1004,-1173,-1642,3227,
    2173,1318,2338,4106,4980,2903,4628,4565,6589,4990,4217,1458,2502,2135,-637,-893,
    -1251,-1608,-2386,-2396,-2062,362,-1763,-1391,-1367,-1265,-2222,-2371,-1830,-2985,-1531,454,
    512,130,-425,342,120,2019,4164,2507,2478,1714,1536,835,-1014,-893,405,3019,
    3169,2855,4149,1613,-1425,-1198,-2072,-3410,-2705,-3323,-3507,-3710,-4415,-5478,-5106,-985,
    -1990,-241,2478,-821,1178,1256,2526,3004,2309,2772,-603,-1125,-1768,-2396,-28,-1444,
    -2657,-1734,-2685,-1917,-2193,-695,3603,3164,3038,1082,-2294,-4801,-4231,-845,-1772,-1033,
    2657,4115,2599,111,-217,-743,-2333,-4207,-4850,-4526,-3903,-1618,-2966,-3202,-1632,-2120,
    -2550,-2086,130,-589,-1149,1647,2227,-367,-1420,67,-743,-251,2903,3579,1318,3830,
    5521,4888,3014,1888,1101,207,3830,3990,4256,2154,-57,-1314,-2294,-3009,-1198,942,
    2028,6193,6405,3748,1729,806,91,-1671,-3671,-1091,386,140,806,-623,-2328,-3913,
    -3106,-2202,-2874,-942,-1082,-106,2652,5536,3811,2333,1734,-2130,-1415,-1328,-2579,-391,
    2280,1922,251,-1067,-3149,-1898,-468,-2367,-1285,-371,2057,-826,318,966,1033,1193,
    -1019,3531,632,2855,3628,1072,-67,-1502,-1429,-1724,400,-1227,2743,3966,1864,43,
    3584,4048,1487,1449,1555,-62,-1072,2579,-1666,-2188,-3096,-1053,-1966,-5652,-3289,-4966,
    -1555,-1415,-3386,-1956,-1265,-1318,-2096,724,86,-96,531,-652,91,381,1676,2821,
    -1318,48,1579,855,217,67,198,-2289,-2734,-2154,-811,-227,-458,512,1980,1927,
    864,676,-1309,1125,265,-2507,-3681,-5995,-4966,-3057,913,1995,2444,719,1811,1231,
    2289,2130,-628,512,1381,2458,908,893,-270,-2797,-1314,-1695,-1753,-135,1265,115,
    -454,212,-1260,-1391,-149,2855,3338,502,690,-700,-1024,-1772,-3149,-657,-86,-1671,
    -2294,-1328,280,1434,2144,3033,289,961,1623,-1874,-1893,-1710,-565,763,835,1927,
    1270,1077,1956,3405,3217,2391,1555,1328,371,-144,-2033,-2444,-1541,-2062,-3009,-2111,
    -2111,603,3357,1826,3062,2333,2681,2246,1623,879,1246,1536,-1004,-2550,-2053,-536,
    91,-801,-2135,-3033,-2714,38,260,-710,198,3000,6169,4594,3275,1792,-1391,-2318,
    -4893,-7536,-4173,-2338,-2299,-893,-1893,-1657,-1130,705,-111,-951,1483,2009,9,-1695,
    -2550,-1830,-304,-971,1632,2347,188,-2212,-2497,-2893,-2444,-1792,-1227,811,2198,2449,
    2202,3342,1874,-1603,-1695,-700,-3734,-2265,-2400,-3917,-1560,-3642,-2439,-1352,-338,1961,
    2463,2251,1159,-1565,-5468,-2314,-391,-1053,1241,2531,2637,120,-67,207,-2975,-4096,
    -2714,-2594,-497,2782,2835,1864,304,748,2285,3009,1222,458,565,753,1512,2043,
    3753,6917,5623,2869,850,-434,-4893,-4932,-1777,-111,1516,1521,3140,3362,1289,1483,
    1299,-1188,-2169,-5000,-4942,-3637,-806,2265,2714,2942,5608,5173,816,-1845,-3188,-821,
    628,-724,1154,1106,1241,-801,-2125,937,-4,-1468,1222,1705,2391,4328,4396,3555,
    2908,1859,2400,2198,2574,2884,1130,183,-1371,-2521,-1289,1574,2048,2342,2830,-62,
    173,9,-4024,-2647,-342,-72,1768,1357,2173,4613,4623,2594,-2758,-1173,-1178,-584,
    -1285,-1811,-2198,-1975,-149,-2299,314,-1314,-2028,-3135,-4169,-256,-101,2362,2521,2661,
    468,816,38,130,2589,555,468,-2357,-1550,-2067,-4314,-1492,-333,-1241,-57,1193,
    2632,545,-1106,-1227,-144,-1429,-1400,1280,758,-120,-391,-3342,-4516,-3169,-879,623,
    1512,2371,1410,3589,3043,-178,-1608,-1202,130,-1908,-1536,-888,-739,2352,3676,4130,
    4652,3666,3995,1280,3009,4352,-1154,246,-2347,-3613,-3400,-3565,-2676,-3753,-2371,-2246,
    -256,1033,574,685,3256,2937,2787,4671,4033,3884,-893,-3903,-5512,-4299,-3874,-3120,
    -2840,-3178,222,3227,1951,231,-198,-1328,-850,-1367,1410,1004,1212,2487,1599,3429,
    579,367,1792,898,1864,-985,-2700,-3333,-2980,-1425,570,700,3057,3367,1801,1743,
    -1550,-1144,-1787,-502,869,835,850,1072,560,-2845,-2681,-3526,-3922,-1932,-700,-821,
    -3294,-4019,-4951,-6787,-5024,-1971,-855,-285,212,241,400,652,4096,4115,1352,603,
    -1043,-1057,-1188,-1932,-1328,-2347,-1574,4,-1342,-1371,768,2299,2425,4710,2429,1111,
    4603,4690,3454,4584,4893,2115,1845,2173,531,768,1405,2710,1400,-507,-2352,-3333,
    -231,-1028,801,2526,2869,4193,4748,3826,169,-1449,-2111,-4144,-4893,-5149,-5396,-3371,
    -3338,-4719,-3473,-1705,-705,434,2492,4043,1917,3149,3536,4724,4342,2318,521,-202,
    -570,-5053,-4801,-6937,-5169,-2826,-2246,-971,439,748,-879,-371,1125,251,-2222,-2777,
    -4835,-3396,-4565,-2898,-1637,169,3265,1434,1439,1541,3637,3149,1570,106,-2217,-1821,
    -159,270,-1777,-2342,1212,1101,1328,2714,1463,1966,1869,502,-1265,-2299,-3478,-3623,
    -4753,-3797,-3338,-4429,-2024,-1971,-1942,-608,-9,-1193,-1420,256,1584,3483,2120,1381,
    3840,3714,3763,3188,3260,1869,-980,-1328,-1927,-1362,-285,830,3212,3632,5449,5681,
    4400,2473,690,-1091,772,1333,-1623,-1763,-3222,-1193,-2304,-2178,-1589,-1811,-1922,-1376,
    -1850,-1946,951,690,1028,-1318,-2367,-2096,-3487,-2198,-314,-2628,-3014,-1265,758,864,
    1202,5082,3850,3140,4169,2739,2874,2797,729,1429,1400,2864,4033,4584,4792,4497,
    -198,-1908,-1777,-2212,-763,-2140,-1347,-3685,-903,487,-980,-415,1584,2120,-874,-2478,
    -2072,-217,-1386,-3652,-1560,-594,-2589,-2599,-3516,-975,-1275,-4772,-2260,-2072,-1922,-2140,
    -1236,-67,927,-1183,-3053,-429,-2579,-4053,-1444,-1217,-1724,-1396,-1193,-777,-1483,-285,
    -1000,-2545,-1212,-1734,-2497,-1260,-1120,531,-439,323,1188,-806,492,951,763,-657,
    1801,1270,144,1893,-690,400,342,154,328,338,1995,734,154,743,-183,1173,
    1072,555,-125,-526,-1695,-2483,-2062,-2932,-3338,-512,1057,830,1222,3202,3285,550,
    2690,1439,956,2768,2811,-1521,-1309,541,72,1062,903,3381,3420,3536,2101,2623,
    6101,6719,5072,4236,5608,5241,2193,705,1420,-140,-1685,-3888,-4830,-4178,-2652,-193,
    231,1821,2405,3265,3256,2120,2154,1371,3512,4444,4000,4144,2879,3169,980,-1396,
    115,2937,4502,2816,1608,671,3062,1318,-516,-111,-893,-545,-2347,-2183,-1256,-2227,
    -4594,-4410,-1971,-1565,-2497,-623,-980,-3657,-3444,-3685,-3647,-1536,-3840,-4570,-3265,-1956,
    -19,4,429,444,801,1082,2975,599,2710,2425,3164,2898,-1289,347,-1115,-2782,
    -4154,-734,-2275,-1748,144,-86,265,512,942,-449,792,-884,-4405,-6120,-3198,-3033,
    -1753,2231,1376,1347,333,516,516,1724,2879,1763,3004,3222,1975,-285,149,265,
    -9,463,2053,874,1086,-425,-454,246,526,1884,2797,4743,1787,1570,1497,323,
    -1217,62,869,-454,521,-198,-2579,-2666,-3429,-1454,-3381,-599,-391,-2840,-280,-77,
    -700,-1434,62,492,285,-193,-367,-1603,-1106,-719,-1135,-178,1473,2082,2309,2178,
    2246,685,763,956,1159,434,-2357,2144,1386,169,2120,2120,458,-1913,-1062,-1159,
    -1710,-2560,-1879,-2202,-1159,-2391,-565,-1357,-1260,3381,3251,-270,2096,2400,-579,-1637,
    -2217,-2623,584,149,198,178,-275,1971,468,700,-898,-734,-2173,-478,-1434,652,
    -603,-2053,299,-772,-830,-2995,-1603,294,830,2797,1594,1888,3541,1729,1222,1913,
    1942,1893,-106,2473,1391,-82,1188,-2014,-1772,1608,1942,2429,1478,-140,1956,-458,
    1357,2082,-647,1314,734,-2164,-420,-2570,-1879,1937,72,-806,-2599,-4014,-72,299,
    48,-995,-2497,-830,-2212,-3671,-1743,-3396,-5526,-4570,-4135,-3821,-4386,-3019,1758,1381,
    33,1990,2115,1637,130,1908,864,193,3038,2772,-705,-82,-352,-82,-2280,-975,
    859,-333,-932,-77,0,1956,3391,2613,1502,700,314,-260,-1444,-2130,-125,-1270,
    -657,-690,-2188,-3333,-4082,-4309,-5164,-3951,-763,9,2719,1719,990,1763,2671,4236,
    3043,3507,3101,2410,1946,212,-2033,-2347,-425,-2396,-178,91,753,1468,787,782,
    1526,1874,3739,3473,280,1811,1309,-1516,-299,-811,-2797,-4400,-3091,-2874,-1893,1338,
    671,111,531,236,536,57,-1497,951,589,690,-1024,-613,1086,14,-966,-1705,
    -183,898,-159,-1497,-995,-193,-149,1082,299,1241,903,743,1478,-1101,-1913,289,
    966,444,-367,-1198,-681,-1338,-826,1207,-396,86,2526,1468,1449,729,-91,1048,
    -43,734,-82,1082,2415,2188,1710,1768,1396,1236,1062,526,1550,1410,314,565,
    478,270,797,-1241,-289,1903,1898,705,1719,-193,-1246,-2207,-2792,-1618,-1898,-2125,
    -2729,-2594,-2091,-3009,-3618,-3120,-1521,-710,-1980,-2328,-1458,-2391,-859,-1256,-2961,-2101,
    -927,-1541,-2212,-1681,-1217,-521,-772,-1227,178,473,222,-429,-318,1289,352,1898,
    2560,1806,1826,1241,1115,2879,1545,859,57,-1874,-1526,-314,671,-1396,-328,879,
    463,869,-19,-589,768,2975,3739,3657,4690,5536,5318,2772,1033,1328,48,-541,
    -497,-48,-666,-1830,-874,1318,1106,1386,1676,2826,2637,971,652,1971,3202,2318,
    299,-826,260,-1946,-1748,-62,1874,777,1285,1149,2227,579,-328,2579,1439,2251,
    3362,3719,5270,3724,-743,2792,666,1169,898,-125,-405,-2869,338,-241,-381,845,
    285,-487,-1231,-2000,-3265,-3995,-3043,-1144,1256,1565,1207,381,352,-859,-2603,942,
    763,-1048,-227,9,-594,-2661,-1207,-1497,-1623,-975,-1710,-2062,-3942,-3082,-2048,-2169,
    -2270,-2173,-1830,-444,-3342,-3550,-1893,-1700,-1309,333,1898,3323,3178,826,1734,1231,
    115,-2458,-2806,-154,-2033,-3178,-2603,-1946,72,-1666,-608,-681,-2516,-1826,-1067,-1352,
    -2009,-3985,-1342,942,2352,6705,6289,3357,5391,3207,1420,-1067,-3328,951,-289,-2362,
    -763,342,-1014,-72,347,1589,4777,4797,3555,1222,657,-386,-333,183,521,1937,
    -681,-1826,-3096,-1816,-1647,-898,1628,1806,3676,4763,3125,115,-1347,-3178,-3270,-487,
    1231,3198,5227,5053,3217,1942,845,-1492,-1526,-1995,-2096,-714,-1396,-1913,289,1951,
    2681,2570,1565,2536,2516,3811,647,864,-371,-1386,859,487,57,-826,840,-236,
    -1318,-2241,-2710,-2357,-2850,-3164,-869,1096,-323,-932,-1038,-4057,-3086,-676,-1038,1570,
    956,-3072,-1386,1371,2623,3019,1130,154,415,2874,-594,-623,-444,-864,-502,-980,
    -2434,-1985,-1869,-3285,381,-1729,-487,-792,-1067,-1193,-1318,-1111,-1734,574,1690,2579,
    3516,1608,57,821,265,-120,628,-681,-753,-671,-86,-434,753,-560,-570,386,
    -318,236,-1826,-772,-1893,-2381,-3024,-3492,-772,-2125,-1164,-222,-236,1019,-178,1487,
    33,2502,5671,3956,3342,2338,198,-1207,-1454,-3169,-4289,-2603,-2067,-1869,-1212,1256,
    1144,2410,2685,2536,5555,4019,3140,-183,-840,599,-961,-2381,-1797,-753,-676,-1555,
    -1420,-1429,-2763,-2932,-2275,-1057,-449,-304,125,-217,-2096,-3613,-3198,-3942,-4507,-4647,
    -2917,-1695,-2275,-512,1057,1797,3599,5710,3439,2362,1550,1439,1458,-386,-1188,-425,
    748,-1053,-1241,1541,1758,1149,-2024,-1985,-946,-1396,251,-140,304,140,893,-367,
    -647,661,-386,507,729,584,-1671,-2038,-1154,-2434,130,-811,-449,-589,154,2009,
    2144,3183,2231,429,-473,-1806,-2260,1154,328,-1975,-1275,-1927,-2096,-1338,869,541,
    -632,801,2314,3193,859,-1077,72,1439,-1057,19,-217,-1400,676,207,-690,-425,
    -1198,-797,144,-1091,-2106,-1748,-478,420,1386,-24,-642,-2507,-4101,-3864,-3159,-3082,
    -3217,-632,-719,115,2091,2101,1797,1681,2874,5125,5236,3990,2821,2106,2516,2231,
    2942,3057,3318,3874,2362,1405,-57,-193,24,826,2434,2062,2057,1980,1294,-1280,
    -2033,-3241,-4657,-3289,-2193,-1859,-1637,-565,-217,-2362,-1603,164,-28,309,280,-304,
    526,410,-1536,-507,24,371,-468,-913,-144,-1951,-3289,-3024,-3173,-2599,-4014,-3038,
    -845,-512,932,-980,763,2830,932,1628,1227,1763,1927,2821,3966,3458,1420,-256,
    130,-328,724,48,1236,512,33,990,492,-14,1125,2816,-53,864,946,492,
    72,-2241,-2869,-1830,-1188,-2806,-594,594,550,937,2719,1463,-1048,1086,96,2314,
    2975,2864,5241,4159,3521,3149,777,516,473,-1879,-859,-294,-599,492,1357,1545,
    1652,135,-1526,-2342,-3120,-2275,-1690,-956,-1212,-975,-507,82,1487,1613,1449,-608,
    -1642,-1545,-541,1888,985,1256,1690,589,1318,1183,487,1628,405,1314,3111,1574,
    1323,811,787,-942,-1449,487,-898,-1043,657,1492,1975,1628,951,1212,990,-1657,
    -1096,-1463,231,729,-169,-2652,-3512,-4120,-5333,-2879,-2149,-835,1222,1275,946,2671,
    1072,-531,623,-942,-1241,425,2289,2768,3536,5400,4410,4487,1584,1038,-1550,-826,
    -1057,-3454,-1685,-3149,-2024,270,966,990,-536,-294,-990,-3468,-1753,-1207,-1101,1888,
    -1956,-3739,-690,-4879,-6314,-4642,-2879,-2995,-3821,-2391,-2806,-3995,-1628,-9,2845,2840,
    3637,3376,-1705,463,420,-584,589,183,1115,256,3801,4415,3714,5739,3463,3719,
    2376,144,1140,-222,-1014,72,-1995,-2033,-3579,-2840,-4599,-2318,130,-1632,-314,304,
    898,1256,2057,1724,1714,2995,942,2314,4613,3874,1855,-217,-1478,-3053,-3632,-2826,
    -2570,-2966,-2038,-579,763,463,1521,1642,62,86,444,-502,2241,57,72,2415,
    2000,3294,2164,2072,3294,1019,806,-483,1710,666,-869,-763,-1159,-2971,-5144,-2000,
    608,2391,2164,1942,811,-690,-995,-2855,-2202,-3400,-2743,-2429,-917,2579,2396,2681,
    888,594,-1449,-2265,-2995,-1516,-971,-1724,-652,-792,-410,24,599,2135,-956,2285,
    2840,1164,4560,2942,2507,3787,198,-285,-299,-1149,-806,-2309,-1705,-1787,-1806,-1700,
    -1004,-2217,-3115,-1739,-3289,-2913,-1724,-159,1685,1608,0,-1202,661,188,260,-120,
    1159,-1647,-1483,-420,-1768,-1531,-2043,-381,-1632,-2347,-1144,280,-1816,-835,-714,-1091,
    2618,3294,1908,2439,1908,502,1173,3038,4120,1893,1468,3164,3183,2560,2608,1381,
    -1816,-2454,-1314,-2048,-4198,-3613,-2531,-4101,-3251,-3280,-4120,-4014,-2961,-1256,183,-67,
    913,908,115,333,-681,318,-1309,-2106,-352,-1743,-318,2536,2202,1623,2183,2318,
    2256,3086,4487,3289,1599,816,1188,1101,2719,545,-38,1251,-1526,-917,-3178,-3420,
    -1487,-2555,-3985,-4217,-4111,-4265,-3502,-903,144,101,3362,2888,1072,3371,3072,1198,
    -1536,-1425,33,-618,1202,1879,1835,3367,5777,5222,5193,4541,2685,908,-164,-1347,
    -4415,-3338,-3985,-5280,-4908,-2850,-1971,-1512,-2222,-2043,980,-463,198,1202,-1106,1193,
    1647,937,-550,-2386,-3584,-2700,-1748,-2589,-1579,-2632,-3980,-2642,-1632,-2400,-2647,-792,
    -763,-753,-48,140,1396,1144,-130,396,2082,975,2193,2859,1603,811,956,2072,
    1734,265,-1971,-82,1657,1352,1323,318,-144,-101,-1497,-1835,-811,-1859,67,-352,
    236,338,1347,3444,3067,908,1908,1792,2130,2120,-1019,62,57,14,-48,14,
    -1942,574,2251,1845,961,-917,270,-1555,-2256,111,-159,-415,-19,821,734,-478,
    -2608,-3618,-2217,917,2937,2888,2492,2338,743,-666,-1222,-3173,-2531,-3690,-5541,-4067,
    -1531,2173,2178,1555,3589,2188,734,-1000,-3874,-3169,-1864,-2125,-1700,-2434,-309,1454,
    2917,2086,845,922,314,19,-1425,53,676,-1173,-714,-570,-888,-14,1599,589,
    -1275,1086,3888,4270,3734,3685,4169,4724,3821,787,-768,-1705,-1449,-1400,-3710,-1265,
    -560,1980,2618,1275,3333,2690,2492,1990,1425,-43,-202,1497,599,2584,3009,3183,
    3555,2077,1086,1386,1454,-1429,-2826,-2932,-1164,1140,2004,1874,2579,3318,2149,1178,
    -985,-618,-1376,-2541,-743,787,43,-3202,734,2806,1903,3961,2797,2463,2086,589,
    -1657,-647,1753,1748,483,420,1381,-497,-1903,-1357,-1357,-1507,-1613,-1565,1473,1516,
    309,917,-154,-1753,-1560,236,710,-618,2072,2777,-1927,-4676,-4937,-4695,-4826,-3584,
    -2270,-4338,-1420,2758,3260,1405,2111,1787,628,2183,2777,2536,-1062,-1275,884,1502,
    323,-1391,-2497,-2898,-1917,-1444,-111,-62,-685,-2101,-2555,-3120,-2101,-1850,-1830,-3178,
    -4004,-3574,-4507,-3048,-1531,3149,2603,3154,4608,3009,2458,-685,-1797,-1193,14,1164,
    -1314,497,1739,777,1004,3299,4362,2487,676,260,-985,-1685,-246,-1497,-536,289,
    -1038,-913,14,594,323,4,1405,2937,971,1101,932,1516,2400,1048,2468,3956,
    5376,6840,4241,2961,2318,-512,-2371,-2265,-2483,-2536,-2425,-2082,-434,-1386,-1434,-2729,
    -2009,-1067,-1541,-1927,-1299,1280,-521,-2352,-1125,-1830,-1657,-304,821,560,502,-57,
    -77,463,647,-942,-603,980,-893,705,1888,1536,415,-502,-1280,-1729,-463,28,
    -763,-2227,-1178,33,-299,-526,1376,1594,-1565,-2004,-3260,-4565,-2927,-1816,-734,487,
    1888,280,-125,1077,-323,-816,236,-1429,-2405,-681,966,2033,3285,3256,850,913,
    521,338,-91,-1357,-1236,-613,-526,-1980,-1362,-782,-1608,-1806,-1478,-2512,-386,-1705,
    -5053,-3217,-1536,-1014,-1333,-729,-1589,-826,-1439,-1565,106,260,-826,-381,545,-178,
    144,-652,-1260,-483,-2256,-1193,1082,3632,5033,3024,3492,5000,1830,1516,492,-1603,
    -1454,-2212,-1642,-1193,347,198,-178,-222,159,787,758,-420,285,1125,2140,3057,
    4396,7082,5164,4671,4415,130,-1454,-2647,-2352,-995,-777,-1396,-178,1173,2347,-1038,
    -661,526,-2391,198,77,2115,2275,2227,908,-323,1362,-1183,-1758,-3681,-4333,-4347,
    -4468,-4685,-4057,-2541,-2570,62,1478,1801,400,739,-125,-2024,-106,1246,956,-449,
    -748,1463,980,507,1637,507,285,657,111,202,-1516,-3811,-2299,-1473,-1913,-1512,
    -2120,-1555,-1178,-1898,-772,-217,125,-801,-1154,-797,-845,-1236,82,434,309,1169,
    748,1130,1647,1647,2038,2425,2835,3125,2207,2371,787,690,-1497,-2913,-1763,-4241,
    -3183,-1125,-1628,748,207,-560,-608,-2193,-1497,-628,48,1565,1067,-753,-328,850,
    1903,478,111,-96,-1371,106,-14,-743,1386,874,140,-198,-328,560,-309,-280,
    28,1772,3362,3386,4028,3497,4062,1405,-188,328,-115,-265,-1478,-603,-1434,-748,
    -647,-2227,-700,-536,-91,-309,241,-57,82,1067,1869,2004,-454,-1120,-864,318,
    0,193,1067,826,-294,1676,3371,1376,1584,1623,1888,1560,-2342,-671,-1357,-975,
    1961,-574,473,-53,294,1739,811,903,2101,3990,1903,-1159,-1859,-2024,-2647,-3685,
    -2637,-4033,-3729,-2623,-1507,483,1241,2265,2294,2724,589,-2038,-1681,-2449,-2695,-4043,
    -3024,-2309,-4227,-2149,-2405,-1797,-801,1497,1647,-28,695,-415,72,579,541,1111,
    2966,3256,3545,4091,3666,3444,2057,2743,2473,2101,458,632,816,-227,-53,-2884,
    -3342,-4536,-4328,-3985,-4801,-1946,-1289,-531,-1164,-2062,666,1057,-367,-1386,-1111,-396,
    -1086,-869,-304,-338,468,-101,478,1647,1067,410,3149,2270,1463,1077,-405,468,
    -1004,-913,-1159,38,1801,1173,1492,-53,570,1371,628,3657,3410,3193,2483,3135,
    3439,864,599,-111,806,333,-1207,43,1893,1198,743,1898,1821,2429,2574,2927,
    1159,1323,2178,1381,966,647,1173,217,-352,-806,-212,0,-985,-1642,-1072,-647,
    -1391,-768,458,236,101,1352,1922,2086,647,420,1067,309,1149,463,222,53,
    -768,260,2323,2657,3391,3202,1285,758,-111,-159,-801,-43,256,82,700,-386,
    -1198,-1845,-2700,-4024,-1830,-2323,-2497,-2811,-2333,-1362,-2342,400,1521,1415,1019,-57,
    -782,772,72,864,1526,1193,1879,-753,-1613,-2748,-2352,821,1415,1289,2140,2130,
    3164,1768,-57,1652,410,-458,-1536,-2584,-3043,-5265,-3879,-3033,-4429,-4449,-3685,-1772,
    -922,-574,-497,1502,135,-1024,-1371,-772,-1120,-3579,-3917,-3647,-3502,-1096,-1420,-714,
    1632,2183,3241,1144,1130,3053,4314,5507,5748,2830,3294,1772,-53,743,797,-101,
    -125,594,-971,-2193,-1222,-1057,396,-821,-2990,-1840,-661,-913,-1835,-57,-53,-1425,
    -1724,-768,-144,1328,3144,884,1531,-14,-154,-782,-2574,-966,-1439,-371,1922,2198,
    1565,2463,2140,1584,1666,1956,2676,2314,2154,1966,1647,1787,-227,91,-1304,-1077,
    -2130,-932,-1961,-966,-685,-512,-212,-2115,565,130,1338,-570,-1487,-2096,-3053,-1004,
    -676,-410,700,1101,328,1971,3125,1859,1420,-1541,-2217,-3748,-3816,-1478,-2270,-1033,
    -1130,-2227,-1922,-1608,-961,328,-454,-2004,-77,599,53,-371,159,-386,-516,-101,
    -164,-1067,-574,173,951,1990,2623,1710,2227,125,-714,917,-159,314,-1439,-632,
    -618,-86,-1212,-1318,-869,-3048,-2164,-338,2420,2342,371,-1710,-4309,-4565,-4729,-3342,
    -2314,-975,-24,367,-415,-2019,-661,-792,487,2014,2014,1806,1555,-48,-961,-1512,
    -2845,-1323,-1657,-28,2072,705,207,-545,-1748,-140,1917,439,2444,1845,1057,2782,
    1632,1652,159,516,-260,-942,-1357,869,1671,-347,381,-3405,-2599,-227,-48,1130,
    -1632,-1043,1285,-19,-449,-28,850,888,1463,2971,1710,2096,2024,-285,710,-415,
    362,1946,1536,980,-555,2685,3198,2893,2903,1855,-96,-995,304,-53,-1526,-1328,
    946,-777,323,429,-946,-1685,-2536,-1806,-1159,-188,768,125,1115,106,454,1608,
    -632,-362,-980,-864,-1671,-2521,-893,-1028,-1550,-1014,-1942,1618,3990,2888,2275,2333,
    3415,995,-864,-516,-381,-1188,-1821,-1903,285,2623,574,-1454,-1057,-1835,-2463,-2338,
    -2246,188,-893,-1628,-1458,-3144,-1637,-1473,-2956,-2449,-3695,-2893,-3251,-2289,-1120,-859,
    -53,154,3642,3608,3864,3874,3062,2507,2096,1816,1913,4618,2468,652,1140,-671,
    357,376,-280,-468,72,-154,-1594,-1367,-1033,-415,971,2101,1502,-202,-1444,-1647,
    -1990,-2444,-3014,-2642,-212,-1038,-1951,-1990,-2120,-2304,-2014,-1661,-2178,855,1183,550,
    1053,-526,-231,-1280,-1309,444,1555,2787,1710,1806,1536,623,1787,975,323,77,
    -130,-246,352,-782,-1053,516,280,797,-1357,-333,942,-589,241,439,-265,-82,
    -241,-280,-1140,-2710,-2309,-1449,-1893,-1647,-903,-101,618,1183,1468,-130,550,1613,
    2318,1183,86,-91,-169,2560,2444,1724,1144,425,-676,-1942,231,1125,521,1323,
    -1106,-1159,-1376,-2246,-2096,-2434,-937,9,2492,3869,3091,2265,1671,685,342,2183,
    1468,-72,183,24,-9,-1758,-685,-9,-497,183,-1000,710,-207,748,758,-2096,
    -845,-135,-376,125,1584,-1951,-1859,-1251,-1618,-1874,-2270,135,1140,1497,1101,2874,
    4927,5009,4521,3429,3690,2323,1347,1628,1067,2632,3473,3410,3096,1724,1507,1294,
    1130,1690,-956,-202,908,-14,-1178,-2154,-2154,-3792,-3521,-2270,-623,570,1536,2768,
    1753,1676,198,270,410,-1613,-458,-734,-294,840,-241,-719,1429,2280,-454,-734,
    -618,618,830,1710,2183,1362,2478,2574,3183,1772,1202,985,1772,3917,3154,2207,
    2241,1265,-565,-1115,758,-217,-1318,-1714,-2714,-3101,-990,-1801,-2140,-826,-19,1043,
    173,-898,9,246,-1342,-2289,-3681,-3405,-1768,-3444,-2381,1144,526,888,289,473,
    82,-1212,-734,-1144,227,231,908,763,67,777,183,-990,-2946,-3333,-2787,-1053,
    -1149,173,270,1149,-2004,-1560,-1173,1028,2154,-826,2144,-1516,-1980,-1743,-4125,-1632,
    -671,1541,1333,937,908,-603,-1777,-3101,-1913,-2236,-1898,-2231,-777,647,1140,125,
    -2420,-2342,-1144,82,-362,1091,2531,434,-797,-2903,-2033,-1357,-1265,763,1937,2149,
    2120,-550,43,473,1603,1739,1231,1748,2347,942,-850,-91,478,-193,-1082,2743,
    2038,1328,1570,338,-449,-217,-458,2768,2130,396,2111,613,1483,154,-1091,14,
    2333,1632,632,942,-821,-1048,-594,-1207,-1652,458,357,-748,-946,415,521,-381,
    -376,1381,1922,1463,1521,671,-859,-1067,-2850,-1685,72,-830,-555,-1425,-2125,-2347,
    -4497,-5594,-4473,-2038,-1173,-3434,-2227,-217,-371,-1227,1207,-1091,1019,1478,-91,2893,
    2323,2449,1444,-381,-599,-739,-830,-550,-1164,178,-724,1473,-777,-618,1164,-840,
    188,-1294,922,-594,502,1212,-1545,-2342,-2405,-1826,-5091,-3797,-2719,-2589,-492,77,
    289,768,763,434,-338,-599,-801,-801,-1719,-1526,966,323,-1318,-1101,-497,-657,
    1410,1304,-28,1574,2951,995,275,333,-1574,-2130,-1338,-2483,-1830,-1690,-1053,-478,
    908,1864,-140,-1111,-2101,367,2188,1376,2241,3487,2000,1690,439,-541,96,-1826,
    -1144,-285,1193,2724,3859,2898,2140,2927,1256,2647,521,-753,-903,-1777,1038,2362,
    1579,1821,1560,2067,1613,1811,1323,1038,1347,1062,367,-1246,-768,178,-739,-2507,
    -1000,-2555,-3579,-1884,-86,2009,425,1314,1256,1304,2057,1318,1845,120,-1830,-545,
    -202,-2198,-1922,-1062,38,-623,-371,-574,-2608,-1053,-1922,-333,323,-758,-628,850,
    1347,-212,2869,1294,1357,1913,1507,444,-570,787,840,62,642,173,603,1251,
    671,956,-628,855,1410,1690,734,483,367,-1492,-1536,-1652,-1342,-4082,-1492,-961,
    -1835,-82,-309,-1043,-2869,-1483,-879,-454,19,-207,-1144,-193,-685,1067,-227,280,
    1434,1661,2140,608,1415,-429,-1198,-1753,-1661,-1371,768,1318,-43,671,318,927,
    2289,618,-516,917,1338,-28,-77,-951,-3077,-772,280,-478,-468,-304,1318,-628,
    -449,966,-193,-178,-2270,-2676,-2599,-1304,-869,-3381,-3439,-2140,-149,-497,9,-1115,
    -966,-951,-1265,144,367,1024,2314,2120,2816,2260,2478,2565,1096,550,183,893,
    956,1743,1410,149,-1410,-1309,-685,-565,-120,-570,347,2942,2806,-67,-797,-294,
    415,-652,19,260,-420,-560,-574,53,48,1236,1072,550,-323,-57,826,1971,
    1676,613,990,1420,-48,-565,-652,-376,-2028,-1091,-584,-1077,-391,386,956,1227,
    1396,53,338,1338,2198,2106,690,1497,1275,1328,2183,1425,1772,72,-1241,-1985,
    -376,-797,-3149,-2062,-2845,-3594,-3657,-4376,-2526,338,164,613,1550,1048,1980,2260,
    2980,990,-816,101,439,1898,3082,1082,-826,-637,-1903,-43,545,111,454,-932,
    -1758,-1628,-444,86,850,777,-526,632,-371,-560,-1347,-2400,-874,-2188,-231,9,
    821,2995,2830,3966,4086,1859,1425,371,256,3265,1695,1492,1565,280,-91,-1695,
    -2091,-3164,-4681,-4584,-2299,-1512,-671,1149,1951,299,951,33,2787,5014,4661,3449,
    2666,2381,2362,1420,-246,347,-1371,-115,2256,613,-792,-801,-309,-1980,-908,-420,
    -1642,-512,1135,700,-594,-801,-908,285,792,917,-574,-1217,884,2202,1584,1270,
    376,623,2391,3990,1714,1449,-444,-1101,-4618,-5096,-5714,-5111,-2642,-1869,-671,-33,
    1280,821,-371,1927,1850,1826,2632,2739,2256,2077,2830,1299,-1333,-1845,-57,-555,
    -1000,-1676,-835,-1845,-2502,-3420,-4681,-4454,-4357,-2304,-516,-1256,-328,405,-1140,-193,
    -420,516,1922,3140,5555,3318,2444,2053,734,2299,3560,1768,289,-835,-434,-676,
    -2135,-2251,-1468,961,14,72,2483,2454,-1270,-1724,-1565,-3492,-449,-1062,-154,917,
    946,753,-1497,-1763,-2280,-1594,-560,-314,536,-202,-120,-1739,-62,2589,2400,400,
    2589,1217,898,2584,454,-1574,-1690,-2347,-1371,-1299,-657,647,-473,-487,-101,1028,
    -280,212,1323,309,140,-299,-91,1241,-314,-521,318,1478,1739,-19,-304,-526,
    -676,657,-1821,-2695,-3768,-4584,-4028,-2971,-2173,-816,236,1507,2125,1439,1574,-1183,
    -2864,-120,-1840,-1681,-154,908,975,1149,990,314,-628,-1555,-2053,-772,-1328,-1120,
    -1028,-1574,-1299,-2599,-449,618,212,758,-797,-1328,-1256,-3260,-1748,-1729,-2371,-1173,
    -647,289,2705,1951,3106,5410,4710,4120,3115,2405,2772,942,1507,753,-458,-1159,
    -1917,-1420,-1178,120,67,251,-1289,-1381,-2835,-2661,-357,-2004,-338,400,-159,241,
    1077,1777,801,-115,314,2386,2792,3463,3526,3111,2164,-1067,-1695,-338,-24,594,
    507,623,183,-2294,-2260,-801,-637,-159,1400,1483,2705,1507,-4,362,425,1231,
    1280,1584,2111,1178,483,545,-874,-1893,-599,-1130,473,1391,91,1236,101,144,
    739,-526,-2053,-1415,-265,-1057,-1599,1323,2531,3376,1173,-652,-444,-1502,67,-62,
    -115,473,1299,1159,-304,-1019,-1164,-2280,-1159,371,2125,2019,106,-405,-729,-328,
    739,82,1048,2357,2318,2603,1386,-516,-381,-623,-2053,-3169,-2903,-1932,-671,178,
    96,710,-1004,-898,-405,4,541,937,995,-1676,-2487,-985,-1096,-2579,-1864,-2473,
    -869,-724,-787,565,202,1666,-1024,-135,-135,-893,1135,352,-1497,-2420,-1057,-1483,
    -2357,-425,541,328,125,1468,792,-1000,-101,908,942,1859,2367,2101,1719,1314,
    405,1106,289,-458,-1217,-2439,-193,193,-164,-140,1183,652,-1342,526,-1671,-1768,
    -2975,-3178,-2531,-3743,-1594,-1454,-2328,-2729,-1439,-2541,-3227,-2657,-2265,-1091,-652,-2502,
    -2159,-1613,743,777,-463,-859,-1314,560,835,966,1705,1574,2434,1198,917,-28,
    -599,642,-1579,410,1584,652,-280,227,1101,1101,57,478,1425,-637,1164,2222,
    1115,768,3067,2647,-314,-285,-932,-1318,521,1613,1681,1690,1714,2338,3038,3845,
    2618,951,444,-603,-961,-1333,-743,603,1236,328,-1463,-2140,-884,-1144,-217,1178,
    115,-507,-932,695,2275,2908,2086,1565,2289,-77,1304,1821,2086,4169,2164,1275,
    -285,1251,1545,623,217,1265,2859,3560,4632,3082,1425,1526,714,-840,-1236,-2082,
    -584,-1111,-2135,-492,-367,-386,-487,-2913,-2980,-913,-1671,-1681,-1338,-3850,-2256,-2256,
    -2328,-927,-454,1714,1497,-251,-579,913,-463,-4,-676,270,-478,86,555,135,
    951,-1657,-1772,-1096,-400,1980,2623,2521,1772,2898,3845,1362,1526,-913,-2811,-2893,
    -3695,-3913,-4869,-3478,-2623,-1473,-927,-1758,-1792,-304,2004,729,-251,-772,-512,1811,
    1396,-53,-140,-1570,-1444,-2038,-1748,-570,-1140,-439,468,1004,3072,3497,2362,3792,
    2072,-314,-1082,-1888,198,1111,1164,603,-946,1256,869,1285,2309,463,-386,-1048,
    260,-62,1855,3695,2154,2603,2333,2251,1898,-1057,-454,-1777,-1241,275,743,2101,
    3555,4251,3352,3685,3879,2077,376,-391,-985,-2396,-1787,-1120,-2111,-608,-1178,-2487,
    -2396,-3782,-3589,-2652,-1420,77,579,961,164,845,1777,1328,1483,1473,1314,2434,
    1657,705,-173,1724,2159,2975,3502,2830,2487,541,-1657,-2091,-2357,-2584,-3207,-1347,
    -57,632,347,-1956,-3149,-3458,-2951,-2743,-1666,280,-4,-739,-48,-2260,-2342,251,
    -299,-2893,-1144,-772,-1285,-1681,-106,1729,1318,1545,1270,-454,980,1425,1067,-908,
    -2864,-5057,-5347,-3869,-2309,-859,671,1574,975,879,-454,173,-323,53,1270,995,
    -77,-285,111,-294,-2347,-1647,-1642,-2173,-985,-227,-555,106,125,400,1140,478,
    -1806,-2536,-2256,-1512,-246,1038,53,140,821,966,-24,-1256,628,-294,-855,-1468,
    -2555,-2275,-1410,-342,2333,3425,2946,3719,2710,2971,3632,487,-1797,-1961,-1299,246,
    -1574,-1555,555,-62,338,260,739,1222,975,-454,-690,-1434,-4,1231,657,-434,
    -1169,-169,676,1666,1463,3270,1797,855,1198,-352,434,-676,-1057,53,1038,995,
    -9,932,135,-1227,-845,-9,270,1033,1246,1000,2700,-72,-1917,-2000,-2628,-497,
    439,-352,289,782,265,719,541,2159,2942,2545,-342,-3381,-3251,-3893,-3545,-1468,
    -980,-1985,-579,695,1985,2879,3154,1685,463,183,-169,154,-1492,-1990,-2628,-845,
    -1101,-2125,-2024,-1874,-782,-57,-492,67,-512,-531,-1434,125,1106,-1067,-144,294,
    -980,-2057,-376,1140,1623,1946,565,-86,748,613,908,275,-159,-1019,256,-396,
    2531,1091,420,782,-714,-608,-1497,280,-1144,-19,1415,400,2821,3946,2082,855,
    1323,270,-1550,-1043,-4,599,-1797,-1531,-850,-2492,-2420,-1478,-483,-19,-777,-314,
    -1971,-1323,1396,-217,159,1198,-429,-144,-391,-1342,-1000,-1719,-729,352,-1391,246,
    2497,2632,2710,1922,2251,2483,657,1000,1603,-396,-521,1903,1758,38,-1468,-3478,
    -1705,-637,-1874,-1367,178,1492,2241,3342,4251,3652,1652,-212,-1589,-1830,-1376,-1903,
    -2826,-3053,-2632,-2565,-2338,-835,811,1458,690,-526,961,314,-666,-695,-1748,-1545,
    -1057,-1913,-1657,-2294,-2758,-1864,-246,-777,-386,1782,1188,2096,2555,2381,1357,502,
    449,144,463,1932,922,1130,1154,1512,2188,1908,782,212,53,-1623,-1826,-1758,
    -1492,-1734,1140,1352,763,1251,62,342,-270,-995,231,1207,-251,-429,-19,-879,
    -96,-19,222,24,-990,164,603,328,719,681,478,-1473,-942,-560,-1782,-623,
    -1845,-2140,-1772,-1468,-1265,-2028,-898,367,753,1705,1106,367,-956,-1975,-1342,-2420,
    -2787,-1913,-1700,-1512,-1782,-1009,-864,-333,642,545,-845,-516,570,-444,4,-376,
    231,1299,864,908,1917,2140,1719,2000,1487,1251,869,-154,260,-942,-246,-753,
    -1502,-705,-1541,-1362,-1657,-1251,-927,-1917,-4,913,1710,4120,4618,5304,2502,1884,
    1381,338,-352,-1164,125,-57,251,1342,1207,-14,-260,690,2777,2381,1594,2314,
    1748,1772,222,830,1797,1927,1734,381,1666,-62,-541,352,-439,-782,-1193,-1415,
    -1671,-1632,-898,0,376,-4,-555,96,-43,318,3120,3516,2188,1376,1053,1898,
    1154,927,864,275,826,-1280,-1202,188,-396,1768,1599,2381,2231,695,661,-120,
    -429,-748,9,-458,169,207,-574,140,-1652,-975,106,-434,367,285,555,1840,
    1386,33,821,-246,-400,-289,-2169,-1188,-603,599,507,-425,101,-579,-579,-942,
    -545,-2260,-2570,-1096,-1333,-1314,-1371,-1164,-1483,-1323,-1681,-2690,-3096,-3072,-2400,-2855,
    -1879,-1086,-1526,-1207,-1753,-1236,-700,-115,-420,-507,1154,1589,251,-183,-265,-38,
    -700,-1057,-405,-1309,-1347,-671,9,-937,342,599,1130,2801,3115,2028,299,173,
    -1193,-1632,-342,521,2173,2618,1816,1700,1352,396,-217,454,608,1057,1125,1536,
    2072,3526,2772,2294,816,140,314,-695,-1840,-1106,-652,-637,603,1222,1908,2159,
    1333,-357,917,1391,1618,2623,2091,2125,2169,1367,1188,-603,-429,-367,-545,-734,
    -82,830,758,478,-72,-985,-96,-1024,-1458,-1154,-1299,468,478,-115,1024,782,
    120,975,449,1178,-304,-739,-28,-62,-236,-2188,-2338,-1415,-1222,-14,-642,38,
    -188,-903,-1859,-1922,-1314,-2140,-2647,-4004,-3657,-2420,-1830,-1338,111,1927,2497,2280,
    1797,1285,719,1922,2594,405,893,1652,855,859,-164,-415,-1371,-942,57,-318,
    -28,1217,1623,1463,1043,-270,227,-1048,-1043,-1400,-1985,-1256,-1149,-1521,178,-1091,
    -1864,-1971,-3381,-1628,-396,198,-91,-1357,714,140,821,1067,86,429,434,-183,
    -927,-782,-2990,-497,-376,1821,1396,-43,594,-1033,628,502,251,1086,-82,14,
    86,1439,159,294,661,-72,676,1362,1608,72,-362,-574,-1144,-265,724,574,
    1367,922,173,72,-787,-1299,-2000,-1236,0,-115,574,-285,-724,-772,1676,2130,
    2154,1338,975,-314,-1719,-270,280,560,-951,-1908,-2265,-3478,-1579,-1169,425,2531,
    1739,2516,2396,1835,-246,-352,-1589,-2140,-1439,-1362,-173,-1299,-1531,-661,-748,-236,
    -96,758,1821,1545,1521,1458,1038,2173,1227,120,550,483,-222,241,666,173,
    560,492,2077,1589,729,1729,850,-19,-671,-1768,-1903,-2570,-1734,-1840,-2135,-2082,
    260,995,560,410,-33,570,1458,1038,202,1260,652,676,1835,3222,2714,748,
    294,91,-1739,376,-671,-700,1594,-565,-975,763,-164,-1367,0,183,830,1526,
    328,1449,1299,1376,275,-922,-589,-1251,-647,-1256,-1396,-1449,-1019,1289,1357,1082,
    149,468,-642,-1285,-594,-951,-1676,-1347,1149,-371,1038,946,-236,565,-28,888,
    -323,-2521,-1613,-3801,-3449,-2734,-2777,-2444,-3690,-2328,-1512,-2768,-1541,386,1748,3062,
    2497,4487,5342,3565,473,130,-4,-1647,-1217,-1038,-1903,-2241,-1729,-961,-1690,-2275,
    -207,-850,-1425,739,1792,-743,705,-526,-2647,-710,-526,-497,-405,-2893,-1376,1028,
    -753,125,-1183,570,2246,405,2149,-198,-1956,-879,-2033,666,550,154,555,-1111,
    -1618,-1869,-1826,-265,-739,-198,-811,-2579,-1309,439,980,1787,1111,2043,2444,1299,
    2207,734,-1289,130,-763,-1840,-1333,-1956,-2246,-2183,-1130,-806,-1574,-1381,294,-536,
    -328,62,1642,1574,700,217,-671,24,1647,1541,323,937,-154,685,429,555,
    1256,140,1198,980,507,1966,1985,1222,1661,111,-120,-879,-1521,188,-1294,-1328,
    -212,-2140,-101,671,1439,1371,1410,3111,3241,4260,3816,1628,463,280,-217,386,
    579,-855,-82,487,1067,130,-391,-193,-661,1019,942,-512,-1710,-1285,-913,-28,
    391,1285,647,1014,391,-700,-1019,-2285,-2705,-77,1492,1565,1690,2463,3502,1502,
    2028,2661,1719,1961,2019,342,-318,1270,1038,62,91,-1091,-1241,-1304,-3101,-1748,
    -845,526,700,-140,671,-1033,-1193,-1086,-400,183,43,874,1207,1797,256,38,
    1560,2565,3067,1855,-647,565,550,-1246,-1000,-362,1120,-458,-772,-589,555,342,
    1869,1705,550,1057,33,400,-787,-908,-1227,-1956,-2971,-2937,-1096,-347,-207,96,
    502,2280,3642,2724,2024,1975,2173,405,24,1101,1004,-502,-927,439,-739,-371,
    -1236,-2111,-82,541,371,-251,-1222,-1975,-1942,-1869,-299,1207,1628,2062,884,-1797,
    -2623,-1797,-2077,-2657,-2256,-2009,-845,555,913,1033,72,-1033,-724,-521,-314,-826,
    -2342,-1516,-2164,-3289,-2251,-2632,-3033,-2599,-2246,-507,-1323,-1516,-280,333,2603,2473,
    1714,1429,-695,-115,-198,-1376,-251,-67,-555,-908,-1893,-768,-270,-1763,-2333,-2458,
    -1570,-1734,-507,734,782,1251,1628,2173,82,-714,-318,-1043,-1280,-280,801,1463,
    739,-144,454,-367,1613,1710,835,1053,801,888,91,1681,1666,690,342,-227,
    198,202,826,-328,-371,2004,2135,3415,3072,3106,2743,1231,1362,-24,-801,-1835,
    -1719,-1502,-1111,1217,1782,2705,3164,1647,-589,-1309,19,101,-28,53,391,1507,
    1212,-642,-628,-280,149,922,1280,3086,3231,3028,2502,1449,449,-246,879,53,
    111,-144,608,1599,946,1289,285,-425,-1130,106,1541,1111,1357,618,-159,-1830,
    -1637,-1222,-125,642,560,1579,1014,507,-241,-1140,-1647,-1835,-2072,-2637,-1077,-1270,
    -2033,-1594,-681,-222,-618,-381,-1260,-884,-2565,-1937,-2753,-1874,33,-164,1410,613,
    449,135,-676,400,-647,-1275,-217,-1888,-2502,-1410,-3396,-4053,-4115,-2473,-1502,-2024,
    -893,-280,985,1685,149,1207,-584,-2840,241,169,-492,-1352,-48,-859,-632,246,
    62,2410,1396,-415,1917,1608,-91,376,-1285,-570,-265,-574,845,-149,-328,-927,
    314,-1956,-1376,681,-318,1241,454,62,-217,-309,502,574,4222,5483,5280,5676,
    3971,753,-497,-908,-971,492,-106,217,-1101,-1777,-1454,-594,-1188,-1352,-260,1231,
    -584,-1782,-1536,-570,-719,33,1125,1314,2541,3391,2405,1632,859,473,-391,-289,
    2256,2758,3512,1835,579,38,-830,-864,67,-1439,-743,855,309,-1652,-526,-1183,
    -2067,-536,-748,323,-922,-1140,-1483,-2004,-468,1623,1169,410,-1077,-1483,-2241,-1608,
    985,-768,4,666,671,1033,222,608,-637,-908,-212,-1497,-541,-1053,-1130,-1314,
    -1410,-2140,-1574,-748,-28,1623,1666,1859,1086,1835,1603,545,173,-927,-2724,-2289,
    -2082,-4429,-4323,-2198,-705,-4,666,2062,159,396,1086,1289,1763,1623,1637,1502,
    217,328,1671,1545,-14,-1033,-1975,-3135,-2487,-1599,-1531,-1985,-1454,-1613,-695,-120,
    405,1173,937,589,1376,2932,2077,927,1086,864,-700,-362,1318,280,1613,2241,
    2719,3082,1763,521,-1966,-2845,-1487,-3111,-3376,-2739,-3376,-1845,-1879,-2628,-1144,-739,
    -1628,-1024,-400,391,-1120,-468,-231,690,483,-671,260,-1173,-178,57,-159,971,
    1961,1729,1289,1169,483,1198,1125,-1265,-1256,-410,-309,1410,2381,1314,111,-946,
    -1386,-642,-714,-2198,-2130,-2927,-1516,-922,-1787,-91,1125,3357,3169,2855,1425,845,
    1690,463,487,1429,256,-246,-1299,-1579,-2710,-4425,-3487,-1541,-473,-869,-1512,-2135,
    -1328,-743,14,1333,2053,1657,2618,1864,608,560,318,304,-77,816,2115,2014,
    1666,1338,106,-376,-1328,-1652,-1550,-1821,-652,951,536,671,1053,188,724,1009,
    1492,1260,-323,497,1415,2516,3671,3231,3405,2227,1144,2362,2603,2241,2217,1057,
    405,-135,246,497,-1082,-2946,-2903,-4043,-3966,-3797,-3357,-2536,-1661,-362,1149,154,
    -1019,-507,-1734,-260,826,1512,1657,1560,1574,1966,1396,425,-96,-666,260,371,
    -579,-1285,-879,-183,-946,-294,371,275,-362,-685,-1690,-768,-835,-1328,-1705,-2545,
    -1130,-748,231,946,555,956,2521,1927,1724,1420,1830,1381,676,797,-72,-352,
    222,454,787,632,570,1033,217,-1628,-1671,-1797,-1647,-1053,-3521,-3038,-2772,-1743,
    -1898,-1458,917,579,1149,1570,2077,1545,2729,3227,2212,2545,734,1106,1294,-241,
    763,429,280,241,-1144,-318,-1874,-3318,-710,-734,734,1840,1792,2227,3265,2391,
    429,-140,-77,468,-1473,-1584,-1294,38,-381,-164,956,357,1082,-531,-1603,328,
    1304,1888,1603,1589,3400,2212,1285,1859,2082,82,328,1502,-806,-594,-289,-1753,
    -1835,-1072,-1826,-2130,-1985,-1893,-2314,-1599,-2072,-1859,-285,-439,613,1193,1502,1091,
    -1096,-396,-338,33,-613,130,72,700,-1178,-1536,-458,-1700,-1710,-3149,-2560,-4256,
    -2531,-1260,-1801,-1222,-289,227,338,-173,-1463,-2207,-3294,-2816,-2299,-937,-338,-434,
    927,1700,1410,-77,101,-164,1217,-202,-67,299,-449,-241,381,768,318,-164,
    -1483,-1091,-1077,-1782,-463,-594,342,236,1444,1714,1753,3376,1613,647,468,-826,
    -1130,-120,2154,2169,2642,3782,3753,3357,2159,3173,3719,2990,1995,4579,1801,3231,
    3748,2333,1714,-62,-338,-705,-125,-2275,-4014,-4125,-3256,-2289,-1787,463,1642,2565,
    3995,3560,3048,1801,637,1125,396,1560,917,217,-942,-256,599,183,-48,-1956,
    -318,-1579,24,-77,-821,768,-251,1932,381,-487,-821,-1859,-1062,-526,714,966,
    1357,400,-454,-884,-734,-1357,-705,82,-1391,-2439,-2193,-801,-1227,-1676,-1536,-2507,
    -2323,-4454,-3797,-3497,-3888,-2130,-2362,449,772,1260,1468,946,1483,1613,120,-1835,
    -2400,-2724,-1265,-652,-120,932,3381,3425,3033,3019,1028,-386,-526,-990,-1792,-1859,
    -1714,-2628,-4169,-4439,-4256,-2719,-1028,763,1917,516,937,-473,1565,2565,149,772,
    82,-1207,-1057,-4,-14,-652,-1318,-3695,-2270,289,966,463,2067,3536,2227,2285,
    487,396,2463,-77,-1212,-1231,-2019,-2164,-1178,473,-710,-478,-222,-1227,-961,1246,
    217,2154,4695,2893,2966,2574,1198,2062,1333,536,-294,376,507,212,1516,1888,
    -492,-2318,-1579,-2526,-2835,-173,323,91,82,231,2835,188,14,1106,724,425,
    -1628,236,536,1917,3425,2975,3053,1594,62,-531,-903,-256,1748,864,-304,497,
    62,115,-420,-328,1705,1043,-888,1386,212,-1710,-1217,-391,-222,-1473,-1521,-1961,
    -140,-980,-2086,1057,758,-48,-251,-217,-115,-1275,-888,115,-468,-705,-362,-2265,
    -1246,-1009,-763,193,-111,-1265,-1463,-864,-1057,-980,-1570,-2772,-2096,-1613,835,1618,
    391,362,91,1096,990,-439,980,1043,1111,888,-420,342,695,202,-1106,-1072,
    -884,82,270,449,690,-797,-2487,-3144,-2748,-115,396,265,2004,1270,-642,-613,
    536,-1275,-787,-661,-898,-763,-1623,-1135,-1850,-1386,241,753,922,1502,429,135,
    1270,623,753,-879,-1797,-729,-671,304,1396,1719,1140,516,971,1888,806,1410,
    763,657,-275,-990,-1000,-1289,-367,-2777,-2874,-850,-2082,-91,521,-178,830,444,
    1637,1405,1019,1574,1884,594,-497,425,222,574,487,-77,38,942,487,-4,
    729,966,1135,-2149,-2227,-2516,-2106,-125,661,2719,2396,1816,1555,1951,1801,1748,
    222,-1391,333,603,304,-1217,-579,333,-62,1487,2342,3797,3280,2787,1458,1429,
    3072,2386,758,-797,-1000,-1251,-2048,-1855,-1246,1565,2927,367,299,1942,1265,690,
    -371,-1903,-2555,-2628,-1275,-1072,-2449,-1787,-671,-1067,-82,-376,-1405,-1782,-2613,-2125,
    -2275,-743,1782,859,362,599,758,-613,-1425,91,241,-400,-135,-154,-801,-101,
    -724,599,1545,671,1004,-623,1178,840,1584,956,-367,966,-739,-1338,-2096,-1864,
    -2768,-1811,-222,-1642,304,-1222,-1710,-545,-362,-1125,-2038,-352,-86,-927,-212,193,
    -289,410,-19,4,-82,-1009,-67,-893,-1415,-14,-603,-1067,-1700,-1043,-884,-400,
    -714,-666,-1077,-304,526,-1879,-545,1478,1956,1971,942,3038,3256,1995,3125,2420,
    1304,2309,2294,1913,2251,2164,2048,1574,1318,1584,1637,1536,-425,-111,-231,-1541,
    -169,-1178,-1371,-1603,-1202,-1381,-333,777,-1057,-106,231,-173,1367,2053,1468,-115,
    -270,1666,2077,1304,1048,2294,2777,1647,864,565,1299,3202,2270,1565,1072,173,
    990,782,-937,-1570,-1903,-1101,-1574,-1086,-797,-425,734,-1159,-362,-212,-241,376,
    1072,1719,869,869,-280,-342,-521,-917,304,-681,-661,454,4,1995,2120,140,
    1072,565,-183,-956,-589,-405,-966,-256,169,101,-62,270,1082,657,1980,884,
    193,550,-429,-454,-521,-2550,-2927,-2289,-2623,-1879,-1241,-869,-2198,-1449,-309,-33,
    1681,376,-14,-77,-1294,-463,53,1613,1289,676,1101,-400,-1734,-1681,-1937,-1676,
    -1637,-2009,-1024,695,-304,-714,-570,-260,-111,-545,-405,-1212,-2468,-2603,-1874,-1420,
    -1183,-396,-82,-367,-1202,-1420,-1053,-1338,410,-173,-637,-1415,-2536,-1338,-1367,323,
    1299,2009,1038,594,454,-1613,-908,-425,-1338,-111,748,-314,1275,1985,1927,2574,
    753,-507,-560,-125,512,-198,-265,-1014,-1859,-2439,-961,545,2241,4289,3685,4357,
    4231,2826,1864,927,1502,2347,1594,202,-67,14,990,1826,3193,3874,1705,2676,
    2473,526,502,33,135,-1217,-231,-140,-729,570,1038,512,642,468,400,550,
    -429,38,-169,-391,-908,-1062,-1289,-855,714,1608,347,763,1328,1714,120,48,
    821,222,1048,169,323,579,-367,-1004,-3347,-4173,-3323,-3574,-2618,-1202,-1294,-1028,
    -884,-2217,-2048,-1188,-420,1859,4125,3077,2231,-48,-903,265,623,1714,1154,758,
    -671,-1845,-1376,-903,-1454,-1222,-927,-1584,-1637,-1594,-2550,-2502,-830,-599,-140,1048,
    855,922,777,483,758,-777,-893,-917,-966,-845,-38,1328,1009,-1169,-275,637,
    53,-995,-570,299,270,-898,-1705,-1285,-1922,-1937,-2309,-1589,-1285,212,734,1396,
    256,-444,599,144,932,1705,1241,797,57,130,497,-903,-2091,-2067,-2256,-2086,
    -454,1057,1449,-429,231,188,86,1555,2458,1714,362,647,545,1661,2067,1676,
    816,-400,-1270,-1681,-1410,-2545,-2096,-1449,-975,855,1961,3275,980,1772,2657,1425,
    1541,-140,-879,-1859,-289,594,-512,-545,473,1468,28,62,-154,-323,-67,400,
    1207,1227,840,512,642,-434,-1975,-1710,-729,241,714,1579,2135,2086,1415,-140,
    -304,-1038,-821,-695,-579,299,-584,-2270,-3763,-2874,-2140,-956,-144,-178,1004,913,
    1777,3159,2671,1198,-1468,-2251,-1816,-3101,-2062,-782,-1381,-1212,-1560,-391,-352,-193,
    1260,937,1657,1019,-685,-2676,-2072,-1685,-362,212,748,859,405,1169,579,497,
    758,14,-338,-995,-855,-1705,-1164,183,439,685,942,1492,478,-178,-198,101,
    -352,753,1309,1483,995,115,-536,-2207,-2217,-318,-130,-91,-9,589,1449,1632,
    942,1685,1289,1512,2536,1700,-19,236,1439,734,835,381,-1154,-845,-1357,-1033,
    391,1425,1386,1144,-352,-545,-748,-1429,-1038,-1753,-1864,-2739,-1632,-2584,-2985,-3473,
    -4318,-3062,-1405,-1613,-932,-357,-695,-473,-864,111,222,1434,1879,1400,1913,1637,
    1536,652,-188,1222,1966,864,714,1536,2289,1917,2265,2487,3768,1734,1130,1024,
    72,-478,956,-19,-2603,-1338,-2468,-4391,-3048,-3125,-1304,1212,0,710,222,-739,
    695,2536,623,1792,1231,628,-570,-1763,-661,-458,-1111,-1685,202,594,1256,917,
    -236,782,-541,-1106,-782,-1608,130,1019,826,202,67,439,1420,1782,835,922,
    1091,1033,1695,2381,1483,1362,797,734,613,478,608,-975,-971,-1376,-2115,-371,
    -1125,-1014,-86,-2144,-2724,-3260,-3362,-2985,-3120,-1434,-763,-275,1120,1816,1816,2806,
    3487,2285,695,473,222,304,922,855,642,357,-164,-1024,-396,-903,-202,352,
    -367,-289,526,695,1584,425,-236,-937,-1144,-19,-367,628,-169,-903,-14,1096,
    1043,-458,-879,599,661,294,323,-623,-632,-111,-657,-1531,-956,-536,-772,-801,
    -570,-251,-521,-743,-681,-1038,-1690,-1671,-589,-1246,-1468,-772,-888,-1285,-434,835,
    855,1550,3449,2859,2318,3415,2937,1917,681,328,-922,-275,-193,-574,-188,1975,
    1898,2328,2526,1724,1705,294,-458,-772,-357,101,1256,159,-884,811,-111,77,
    526,1492,1371,-231,-971,-1299,-589,-101,43,444,869,-1082,-410,72,-91,-671,
    333,632,1917,1227,777,608,-855,-666,574,289,-589,-2376,-1676,-154,-681,-758,
    -2202,-1574,-1275,-1792,-1449,-14,-1057,-144,294,748,376,-666,-801,-1454,-1743,-1154,
    241,352,-236,-207,1140,608,-797,-1531,-1260,-463,-637,-207,1768,729,4,-144,
    -294,-82,-1647,-1415,-545,-1318,-1299,-927,-202,1299,338,251,222,-101,-1096,-1048,
    333,159,130,-48,-318,202,-826,-2033,-1400,-1106,-700,-526,72,391,608,903,
    1352,420,-444,9,-352,-173,-550,-1014,-864,-956,-1014,-1125,-294,719,1545,1265,
    1285,2879,2690,3222,1980,-400,-275,111,-314,144,855,618,241,304,884,67,
    318,-719,-1367,-1294,-913,-869,-1212,-1130,-1251,-2038,-1391,-159,-1024,-1140,-1628,159,
    405,763,275,236,1400,1294,1400,1879,2053,1323,1710,2623,4454,4347,3772,3826,
    3352,2260,787,-608,72,971,-400,531,14,1328,3202,1835,1927,3144,3120,2512,
    2057,1057,-178,-729,-82,-347,-1091,-1454,-1323,-855,115,-565,425,1381,1014,743,
    753,-468,-1574,-2159,-1850,-2024,-1502,-1763,-2251,-1801,-2120,-1130,-314,-342,-903,-1879,
    -1879,285,1135,1275,1439,676,48,362,371,821,613,618,2246,1444,719,763,
    -1599,-2101,-2594,-4062,-2922,-2082,-2038,-850,-439,82,72,-140,294,400,449,-14,
    -299,-386,-1603,-811,-705,-835,-1623,-1338,-367,-135,-666,-1483,-811,381,1231,478,
    840,1478,-690,-956,-328,14,729,-120,-67,-1444,-1946,-1473,-966,-594,-106,-574,
    -1826,-1826,-913,-4,772,2188,1584,898,125,-1396,-690,-2140,-2019,-1541,-2140,-2623,
    -1729,-173,-43,304,565,1357,2318,2937,1652,690,1671,1130,743,-1111,-1497,-2053,
    -2594,-1806,-594,-246,-280,555,130,352,-956,91,178,-202,1449,400,-830,202,
    753,589,-270,-86,661,1338,2019,2961,1217,-1927,-2014,-753,1207,33,-1120,657,
    821,956,1106,913,2154,2594,2550,2695,608,-381,-729,-555,-980,-173,-154,966,
    748,91,-705,-1246,-608,2077,2318,362,439,-1671,-1859,-19,468,801,1531,1700,
    82,173,855,-400,-550,-1024,-589,-753,-599,-753,661,-859,314,57,-144,405,
    1768,840,-487,-1275,-2492,-1768,-1004,-381,-111,1391,1207,72,265,1526,545,1135,
    -975,-2777,-1850,-2526,-2483,-1526,-956,-705,531,690,-830,-106,304,67,-125,608,
    256,-801,-1444,-1951,-1458,-864,-1545,-995,-19,-154,381,-371,188,531,-835,101,
    -811,-1613,-845,-1130,-468,-164,-188,-787,-227,705,-77,1048,2647,1463,1357,922,
    1067,864,893,1719,115,439,1014,758,251,-492,38,111,492,594,-734,338,
    -415,-690,676,-1502,-1555,342,-202,-487,-676,-1265,-3057,-2367,-135,-536,-1140,-608,
    -101,835,1028,2193,3256,1869,1913,1357,1637,1000,536,956,-879,-193,2053,0,
    -77,-212,-1033,-4,-135,483,685,405,1579,299,38,82,-1251,859,28,-154,
    2115,1091,2294,3724,1855,710,1405,1217,222,1309,1734,545,739,579,516,603,
    608,-178,-256,1637,1265,758,347,888,304,-140,560,-666,-207,-391,-850,-657,
    -2057,-961,454,-623,1222,898,-169,1154,1285,2333,1541,1043,96,-1173,-1821,-1434,
    -1391,-995,-1623,-1570,-946,-806,-864,-1763,-1352,4,772,565,1173,1541,855,859,
    400,-154,-1275,-1565,-1198,-1690,-1212,-995,-1594,-1797,-893,-1420,-2323,-2207,-1033,-285,
    -72,-1193,-1028,-1328,-903,1318,1777,396,318,33,-347,502,1164,1217,-207,-222,
    -850,-1106,-898,-888,-560,-980,-1487,-1275,-1710,-1608,-618,729,400,-589,376,1091,
    2285,2140,1613,-289,-1608,-1169,-1246,-212,96,-444,28,-487,-236,342,1111,1260,
    251,492,91,-729,782,1130,492,429,-526,-1173,-1743,-1246,-1589,-144,1140,758,
    1067,362,159,-236,-830,-1415,-1135,342,396,574,362,835,1082,661,1106,1077,
    342,458,1381,2222,1922,1376,2135,2140,1724,560,-275,-2000,-1502,342,-352,589,
    946,985,1367,1028,458,-608,-135,265,449,362,-816,-357,-135,710,318,-893,
    -521,-1251,-874,-1256,-1178,-502,38,956,942,-173,603,1487,1507,2314,1019,1111,
    734,-4,173,9,96,541,-565,-159,396,193,-265,-1004,-961,-1154,362,1072,
    1154,1101,903,1536,772,-1130,-2536,-1405,-1164,-1821,-236,560,376,-628,-367,-347,
    -845,-801,-323,-2246,-2685,-1758,-2091,-439,-33,-869,19,-19,1256,1260,178,400,
    1458,2908,2821,2009,-86,-594,-502,-1198,-478,-864,-1521,280,299,-212,-1777,-1516,
    -439,-855,454,-454,599,1671,1816,1256,-396,-1739,-2381,-1342,-1835,-1782,-1289,-1444,
    -1178,-1884,-1637,-1768,-2657,-2246,-1231,-43,82,1057,855,2458,3574,3236,2637,1536,
    1410,1188,811,-483,-1507,545,227,-560,927,125,-695,-149,-975,-787,-400,-1400,
    -1531,-1019,-840,811,-299,-1821,-1111,-874,-429,-1096,-980,-1743,-985,420,1164,1792,
    589,1652,2526,1763,1309,1202,1748,603,613,-125,-347,-487,-1053,-444,314,164,
    -140,584,-570,-1314,-492,-285,-82,-342,2086,2497,1608,1270,1048,1816,1632,1231,
    782,-178,183,748,801,285,289,1400,1512,1280,-4,-251,357,550,898,347,
    -1000,-2106,-33,-183,-526,531,-294,-777,-864,913,1091,932,429,-222,-753,-1458,
    -850,-468,-1758,-618,903,898,28,458,1014,-120,632,811,-251,275,840,304,
    -526,-541,-642,-125,594,845,1144,2309,657,265,-1043,-2338,-2347,-2536,357,1869,
    550,922,1497,-705,-806,-990,-2057,-3352,-2642,-1531,-2362,-2314,-985,652,1859,1570,
    -830,-1309,314,241,1570,1096,1048,405,62,1043,879,1280,816,-135,-91,-2251,
    -2400,-1275,-1444,-285,-2106,-782,-1067,-1859,-758,-821,850,-53,178,-207,-1202,-1019,
    -2038,-835,-956,-1879,-1536,-463,-937,-1700,-594,-227,-2260,-2758,-285,-96,1309,1560,
    2183,1879,1033,2294,1115,1256,1444,1285,2043,2130,2555,739,463,801,24,1062,
    -1024,-140,-86,0,1483,1048,859,729,1202,-217,-371,-381,-77,-729,-1193,-212,
    671,-289,-2096,-1714,-1734,-579,-338,1628,3140,3400,3985,2381,1222,-4,-1521,-1111,
    -86,560,1241,1429,753,-1507,-2347,-1555,-652,-33,792,396,1193,1956,690,1009,
    637,-864,-1125,-1347,-217,-159,-24,-613,-864,463,512,86,-130,-1067,-613,1033,
    -1086,-1275,-420,1251,1072,816,1845,227,-2086,-2420,-884,-1531,-2507,-1956,-2507,-2608,
    -565,-1541,-1811,-777,-1536,676,879,260,-772,-2502,-2082,-2835,-3169,-1632,-270,106,
    376,1294,2318,1289,-840,-1599,82,-1048,-1149,-376,391,-217,-855,-130,-265,-144,
    -821,173,961,2608,2555,1241,2521,2000,2444,2748,1729,685,-342,-642,86,-908,
    -917,-294,-1526,304,521,1314,2173,1169,1183,1768,2400,1603,1724,2062,787,1613,
    623,-869,-1096,-111,-1342,-1246,-420,-2285,-1260,-1275,-2120,-1748,-1241,-1202,-797,1125,
    1241,497,1821,748,2033,2748,1173,-342,-869,-458,-2888,-903,-1202,-1753,342,-917,
    -1458,-642,396,1154,1772,1594,594,1850,1830,154,1681,859,-589,541,570,-43,
    294,-743,-120,-57,700,1797,1062,2154,1352,903,1483,1690,144,314,77,-1898,
    -1386,-1415,-1961,-1642,-956,-1270,-1053,-468,1415,1526,1294,710,859,618,-1396,-256,
    241,-33,-130,178,140,-246,1101,1188,376,-714,-772,-661,-806,-565,-478,57,
    -830,-734,-507,410,425,-507,-1294,-1714,-1714,-1420,-72,618,-101,-628,-275,1444,
    898,-111,198,309,-318,1202,2439,536,1004,1111,-468,-526,-768,-1352,-932,-492,
    483,541,1106,-28,125,492,86,178,-724,946,256,-130,-932,-2304,-2236,-2260,
    -1038,-1246,1067,830,1449,1748,405,570,-772,-1106,-1371,-1913,-2251,-2763,-2589,-1468,
    -618,154,869,758,1685,1758,719,1821,1864,2357,1705,816,560,-560,-932,-1275,
    -1545,183,-652,-1053,227,318,903,1082,1570,922,594,0,971,1091,-758,1096,
    922,304,1169,512,492,120,236,1014,1212,1468,449,-323,1000,-579,-2009,-2173,
    -2541,-2057,-1647,-391,-990,-647,-647,-202,937,1048,1570,1342,1415,1086,1362,2376,
    2671,2086,2173,879,-1111,-2072,-1000,-811,-763,-227,-14,289,-231,1241,2227,1657,
    2000,2241,425,0,-289,202,685,1193,1009,599,1183,1086,1212,159,28,-685,
    -323,-1038,-1628,-1724,-1869,-521,115,304,483,347,1478,1038,-381,-91,-1420,-33,
    -19,-48,-618,-1193,-1024,-2420,-1497,-1458,-1410,-236,-811,-1048,-1173,-265,246,154,
    734,917,-72,28,19,-217,19,-28,-444,-367,-164,-859,-169,-811,-1183,-618,
    -932,144,314,-1270,357,-806,-681,-236,-2115,-1695,-130,-270,671,966,-632,536,
    743,-169,-53,-376,-72,-690,-1251,106,-149,-183,198,299,236,-111,-772,-763,
    -1396,-1637,-1309,-2014,-1304,-2077,-2082,-1864,-893,-777,-454,1642,-405,260,-826,-1265,
    -362,-333,700,676,859,-323,183,1082,-62,-367,173,207,-545,-396,-318,-265,
    149,541,830,1782,2729,1932,2188,2396,1628,1072,-541,193,966,637,1584,178,
    -154,458,-1318,-1463,-1599,-2169,-1338,-1966,-1574,-946,-632,125,864,956,1502,2217,
    2289,2594,1478,1149,2188,2405,2497,2314,2135,1381,-154,-1217,-734,-251,-140,458,
    -328,816,1217,927,1217,328,420,-1115,246,1043,1685,2154,323,405,425,478,
    729,565,714,758,792,642,1222,111,270,1623,961,1487,980,1545,671,212,
    613,-492,-1062,-1599,-1545,-724,-352,-1091,-2033,-1405,-608,72,826,792,1231,0,
    -811,-357,-2241,-2033,-2579,-1531,-806,-1381,-782,-2497,-2647,-2560,-1444,96,-410,381,
    613,550,304,483,753,-951,-347,-1826,-1642,-1342,-1830,-1053,-1289,-603,-985,-207,
    -24,-594,-357,-1371,-975,-420,246,657,1019,246,-1014,-1309,-1927,-2265,-1299,318,
    792,2347,2207,1671,739,-86,734,-140,-246,1502,700,-869,729,1125,599,1251,
    570,-376,-739,-574,-1091,-743,-53,357,338,202,-690,-1251,-1555,-2270,-2115,-1299,
    -521,-1347,-1188,-1632,-772,-1458,24,864,-67,2101,2338,942,135,1154,275,-1458,
    -545,-777,-1956,-1599,-961,-1014,-714,-231,-391,777,2144,2463,2473,2579,2149,2763,
    2019,2101,2082,1714,2183,855,-1454,-2072,-2009,-2251,-487,-898,-1198,-473,-1589,-1169,
    560,2149,2666,1478,1690,550,-1497,-685,-2521,-1739,-1314,-1371,-400,-1599,743,541,
    603,314,-671,57,1299,2004,753,879,-299,-265,381,-304,-2072,-2806,-961,753,
    724,-289,396,-357,2405,2497,2734,4357,2763,816,115,932,-444,-1990,-1710,-1942,
    -2478,-1193,-1135,-1188,-1077,1405,1777,4,966,125,-613,1217,1797,816,9,850,
    -120,-917,-72,-884,-1492,-768,-734,-1840,-743,927,487,1198,1855,1328,1115,685,
    -57,0,676,-328,-898,-1294,-1328,-893,-1188,-19,826,850,1884,2753,2449,1357,
    1618,2053,1942,198,-1739,-2473,-1386,-1695,-2719,-714,-768,-140,-381,-1130,-1178,584,
    768,86,908,14,869,82,-67,-473,-1628,-980,-951,-82,-603,-1879,-1323,-434,
    -9,314,468,1265,342,-135,-9,-753,82,164,256,-1101,-454,801,-415,-521,
    -449,-845,-971,734,2120,2386,3318,2521,2652,2966,2202,1613,937,-173,-2106,-2975,
    -3613,-3062,-3207,-3159,-2478,-1342,-521,-859,-632,91,541,251,-28,101,632,207,
    149,792,1338,314,1135,545,4,-342,-1106,-545,-342,-14,-304,4,1033,487,
    -531,169,-91,-111,91,140,1101,1642,2236,3753,1739,-96,173,309,-140,-1024,
    -28,816,1285,1193,869,1357,869,758,710,603,439,202,-487,-893,-1342,-1396,
    -2101,-1946,-1120,-362,-1328,-516,-260,-1256,-280,72,545,-77,-429,-188,33,-9,
    323,-1149,-1111,-24,-468,135,763,603,1086,1130,1449,256,-222,338,77,415,
    82,309,1072,1386,-164,-188,652,913,1062,1048,671,-458,222,-801,-1874,-1352,
    -821,-855,-251,-405,-473,-28,-212,-246,-1280,-2753,-1768,-1487,-671,458,-227,236,
    -342,-497,-758,-1082,-48,-241,-1333,-961,-62,434,86,-425,-705,256,-835,502,
    1879,816,2347,1719,855,2265,1695,299,-24,43,405,-48,-130,-371,342,400,
    -806,-439,-541,159,9,-227,-685,-86,323,-1096,439,632,-657,-135,371,33,
    169,-570,-666,-352,188,-1043,-628,-222,333,811,-367,-338,777,898,38,1028,
    1942,483,-695,-439,-1603,-661,942,-391,-280,1318,2024,2415,111,-478,67,-550,
    -917,-1396,-1038,-1492,-1932,-676,-724,367,1285,1739,1763,2198,2599,1768,2198,1565,
    1589,942,599,628,-801,130,159,-536,782,405,893,1821,260,280,-314,-19,
    985,-77,-101,-1386,-2057,-826,-1289,-1106,-1135,72,937,-149,-367,217,666,980,
    -251,-661,-173,420,-82,-1763,-681,-270,-1053,-657,555,898,1410,1057,86,-961,
    -289,1183,647,43,-545,-531,-318,-2106,-2352,-2748,-1763,173,463,990,111,-251,
    975,415,444,966,1048,995,753,690,888,1000,2086,1526,1062,2014,2038,1202,
    294,-347,-1169,-1652,-1550,-1333,-2149,-2632,-2468,-2202,-1492,-2270,-2579,-1917,-1961,-956,
    -1371,-1318,-748,-893,-710,-410,439,579,135,1154,579,676,1265,1657,1840,-280,
    -555,763,-159,14,-405,-410,-1362,-2381,-1314,-468,-642,-381,-888,-1884,-1714,-758,
    478,82,-265,-43,1183,1995,1246,43,-1130,-1014,-1425,-2289,-429,-835,-386,231,
    -850,439,202,9,357,285,2014,1908,1371,1478,632,560,434,1410,3028,3193,
    2502,1024,2135,2468,1120,1628,120,-86,-473,-724,-1777,-3507,-3768,-3671,-3444,-3347,
    -2497,-1951,381,1140,502,1487,2159,1816,1449,-454,-826,-695,-719,342,855,743,
    1971,1840,2004,3280,3256,3309,3570,3333,2347,1328,1048,425,173,-391,-1154,-787,
    -1082,-608,-507,-222,275,473,623,-492,-1801,-2198,-2652,-1835,-1763,-1946,-1729,-927,
    1405,289,-570,-917,-1371,222,1173,207,265,545,-642,-1101,-1178,-1222,-676,1830,
    2661,1705,1338,893,169,-304,-913,-1555,-1531,-1140,-1995,-879,-135,985,2207,1608,
    2314,2067,710,-193,280,1260,-222,-62,347,57,1347,2386,1502,1589,1275,676,
    516,-700,-884,-1333,-1444,-1637,-681,-1019,-1840,-463,1053,743,768,792,483,24,
    -429,-1115,-2917,-2719,-1879,-1251,-555,487,1072,434,-48,-632,-67,-516,125,1338,
    2222,1666,661,72,-714,1299,613,-367,1256,526,-739,-1429,-1487,-1391,-1439,-980,
    516,951,1985,2048,1555,429,-845,-1236,-2487,-3024,-2782,-1294,-975,-1371,-2057,-2285,
    -2898,-2657,-1473,-1458,-222,681,2024,2603,3033,3265,2198,1811,1212,913,-792,-1333,
    -2516,-2497,-2521,-2502,-526,236,14,797,879,1072,961,888,454,38,782,-338,
    -2304,-1748,-1545,-2256,-2222,-2855,-270,758,1309,1855,1135,2043,1560,-743,-227,-154,
    -328,-111,-9,1913,2367,1743,1623,879,487,1705,1690,1241,2608,2985,1241,1579,
    1265,333,53,86,975,-352,-913,-1758,-2188,-1439,-541,-96,-347,-719,-990,-260,
    260,1386,1913,2434,2251,140,-1700,-1739,-2367,-2487,-1661,-1275,-1420,-913,-1444,-473,
    217,-961,-1333,-739,164,-381,1217,1352,661,1231,309,-2212,-2149,-1942,-652,328,
    1096,2516,1743,2381,2149,1830,2280,956,285,-492,236,-396,-1053,589,72,710,
    816,1072,1241,1294,1342,285,-149,-473,-1425,-985,-637,-1516,-1338,-1502,-990,-1280,
    -1536,-1120,-1265,-367,-38,260,-1251,-2468,-2536,-1507,-1115,-149,-67,-1478,-207,1207,
    1661,2202,2618,2125,1299,478,-275,-565,671,-91,-265,318,352,594,743,951,
    739,304,917,888,908,1367,613,859,-299,48,410,-1130,-903,-811,-690,-845,
    -449,130,-400,-265,570,584,903,1154,714,657,-594,-946,-971,-657,1004,560,
    1285,763,874,212,86,1067,-1265,-806,202,-19,-1024,-618,82,-1439,-1415,-2091,
    -2004,-241,-106,38,695,-444,-1202,-371,-685,299,1014,1289,3101,2922,1855,1951,
    995,497,314,-405,-458,-62,-705,-202,-637,-1202,-173,487,48,-714,-1053,24,
    72,-53,-516,-357,-222,-371,-72,-43,835,-164,-1111,-700,-806,-1222,-1434,-57,
    516,1246,2507,1120,1135,2173,2072,2096,1579,734,753,-212,-1169,-1285,-1468,-2173,
    -2053,-1222,748,714,33,-280,-231,86,1251,690,-608,-256,-1222,-2164,-1748,-1632,
    -1371,-1913,-1314,-840,-1647,-280,1222,-62,-579,57,-38,1671,2599,2236,1574,-149,
    -1420,-652,685,1888,1154,38,-1183,-1183,-362,-14,-48,-1111,-1743,-1420,-1647,-2125,
    -1710,-357,-574,-391,-241,-299,946,1086,661,676,913,299,434,792,574,1594,
    3342,3091,1632,1903,2318,1033,1086,2082,922,565,-57,-971,-396,-367,-400,-1101,
    -1681,-1584,-845,-657,-1420,-1521,-937,-1294,-1859,-1922,-1000,-347,-801,-342,-835,-338,
    410,584,1125,1357,2521,2149,1787,1188,1212,1502,-120,-111,-695,710,62,-1082,
    178,-57,38,260,1676,1502,1159,1217,801,-144,-1507,-1618,-1753,-1632,-1473,-1531,
    -1502,-893,-724,-159,869,24,-164,149,685,1884,2077,1705,705,-483,-169,-135,
    323,743,-328,-405,-183,154,1487,1285,1623,1338,768,1275,961,251,516,483,
    14,400,-207,-782,-1043,-1545,-2685,-2884,-1676,-1550,-990,536,67,164,565,483,
    328,536,1028,1207,1454,1082,1241,1294,1183,425,347,120,-734,-1410,-1555,-1048,
    -1120,-227,-1391,-1550,-589,-212,-603,-826,-178,-985,-2077,-2400,-1879,-1671,-1787,-2057,
    -980,743,449,251,463,806,-86,444,1101,294,1067,942,864,917,1420,-357,
    -666,144,-294,-396,-1623,-942,-2038,-1743,-1067,-463,-86,-1125,-903,-526,96,-1183,
    -1371,-1458,-1391,-1048,-314,420,439,352,840,376,-864,-1009,-289,-628,-1207,-782,
    -202,545,1082,1299,2352,1497,657,367,236,560,207,-275,-154,-367,-903,-908,
    -328,246,280,-415,-82,-14,-946,-695,-188,-43,-449,-4,-420,483,-333,-381,
    -86,159,1198,2014,2685,3024,1975,1347,1164,57,-149,-265,-574,-468,531,1285,
    1275,1376,1884,1183,507,82,275,531,-125,-159,-304,-82,-251,159,1125,1594,
    1309,1792,1439,1285,2265,2314,1671,579,719,241,-285,-560,-507,-536,125,405,
    840,816,77,-149,-285,-884,-1801,-2164,-2391,-2835,-1352,-874,-584,-130,821,507,
    425,1294,309,231,-1381,-1864,-1642,-1202,-53,96,115,299,19,280,874,565,
    -96,454,-898,-1550,-768,-1879,-570,-1531,-1700,-1391,-1444,0,-1106,-222,289,164,
    0,-376,82,-314,-304,574,1647,1874,1792,2449,3642,3019,671,541,1710,2101,
    1536,1038,1202,1405,1265,1019,2140,2062,1845,2550,594,-19,-96,-942,-594,-28,
    400,251,-497,-1043,-1599,-1594,-2120,-1468,-1053,362,1077,149,-903,-743,-125,-811,
    0,207,608,57,-705,-719,-801,-386,72,961,1439,1787,1318,-275,1130,710,
    -545,144,-531,-671,-473,-425,-415,-1850,-1913,-2555,-3386,-2265,-748,-1024,-1178,-748,
    -289,-826,-246,893,53,357,753,1256,1193,995,536,-657,-241,-565,91,787,
    1072,1410,338,231,-1710,-2492,-2676,-1497,-1202,-328,-217,-1309,-1507,-3884,-2898,-1169,
    -125,1038,1333,1362,1251,545,-304,222,468,434,-77,-1536,-2613,-3000,-3328,-1845,
    584,1434,2260,719,-101,159,874,995,589,-584,-473,1405,-347,-454,-173,222,
    -961,-376,-893,-2376,-961,-599,-555,1367,971,-198,-787,-1376,-497,256,840,879,
    956,652,-193,-734,-531,-719,1144,806,1642,869,-43,685,227,1700,1516,1183,
    1425,874,1009,-231,-473,-285,-1231,-1106,-536,-850,-1125,-1178,-1193,-2434,-2758,-444,
    1231,1487,574,835,811,391,758,652,1062,1425,449,487,-1231,-2000,-729,-1125,
    111,932,1792,2531,584,618,-497,-1004,-251,-304,1579,893,-14,-33,-1328,-777,
    -946,-1024,-1193,-130,478,96,-159,-893,-164,599,700,19,-67,-830,1144,1613,
    280,623,140,0,-323,-608,1270,1657,1541,1951,362,623,314,995,985,-710,
    -1454,-748,-806,-1169,-487,140,256,-913,-1096,-241,106,-130,246,309,-758,-574,
    0,-318,748,1178,1371,1661,1144,1879,2594,927,468,299,314,830,971,-217,
    -28,468,178,-24,613,198,869,2062,483,-463,-1816,-1743,-2299,-1734,-1072,-2729,
    -1758,-835,-565,-62,-111,1101,1666,2309,2294,574,-188,560,222,898,782,763,
    -971,-946,38,-1260,-96,-4,512,555,-96,-149,-318,-362,-700,-1294,-1763,-1454,
    -859,-632,-294,-396,-734,72,753,1057,787,212,-425,-637,-251,-328,164,637,
    1115,1473,1227,1647,705,115,584,-657,-1111,-1130,-1729,-1125,-33,-371,449,908,
    -222,-816,-217,265,661,1251,599,-1014,-2473,-1342,-1314,-1483,-1144,-2193,-4,-38,
    178,1120,-159,-212,1125,2516,1927,1212,1410,681,-739,-647,-289,328,-507,-821,
    -898,-946,-4,1797,3371,2400,1758,1632,1198,685,835,-33,-1280,-2980,-1038,975,
    874,719,-758,207,-560,579,1671,801,1434,801,-48,188,1202,782,-594,-304,
    -381,222,1140,352,289,681,-67,140,265,975,352,-318,347,-280,-212,140,
    260,-275,-164,-1053,-2072,-801,-681,-966,-1057,-1859,-2154,-603,1541,526,-565,-623,
    -294,-536,-927,-922,-1647,-1801,-1019,-1024,-642,173,-159,874,1657,1053,763,584,
    521,309,149,647,265,-1888,-1260,-990,-1739,-1995,-2236,-2004,-1647,-1183,-1227,-1342,
    -1149,-1241,-454,917,657,1222,1164,48,222,1183,-1053,-1642,-2869,-2657,-1125,-2140,
    -618,260,570,1521,1531,956,792,1265,1526,405,550,956,53,-82,314,-1531,
    -2275,-1217,-768,96,1270,270,-1178,-1115,207,1570,454,850,1019,434,816,1434,
    1115,830,314,884,1149,956,2942,2323,1449,1256,246,-1647,-1623,-787,-531,1028,
    1599,2077,1043,1062,792,-82,130,-599,285,-24,38,-159,-391,367,-1154,-1222,
    -1275,-1492,-24,613,1420,1227,-922,-207,579,-623,-207,-1067,-1328,-666,-294,188,
    917,1487,2695,2714,2144,782,72,618,497,526,956,560,-1169,-1072,-637,-72,
    -806,-521,120,-270,748,1396,1028,1584,579,-1657,-927,256,-681,410,202,-623,
    333,-574,-1130,-908,-439,77,-164,14,-62,-705,-2275,-1222,758,-1072,-478,14,
    -1318,-956,-623,57,512,280,1164,-241,309,-381,-1053,-227,-724,-695,-1062,-333,
    922,483,1004,1758,-946,-106,787,541,86,-77,-405,-1429,-294,33,-840,251,
    48,-1202,-772,-43,-589,-908,473,487,-1009,-285,-280,-1603,-323,666,1444,115,
    -125,9,-1072,362,753,115,400,-420,-101,628,1004,53,-1019,-420,-342,-739,
    -971,-111,299,400,294,342,502,850,657,-231,188,676,1149,1526,816,-560,
    -685,-811,-1864,-898,-797,-1033,-241,1545,2714,2183,2091,1449,-367,-193,594,777,
    1222,1207,792,478,-178,-584,-1067,-1265,-207,-72,628,-101,125,-468,-594,-758,
    -1318,-309,-676,333,101,227,893,-188,-975,-1222,-1859,-1391,-256,-584,-241,700,
    1980,2091,1603,1685,1014,1869,2342,2386,2396,2758,2420,917,-685,-507,-946,-1280,
    -1787,-2714,-2434,-1236,-48,415,570,-666,869,-1956,-2106,-536,-1647,-463,-444,246,
    246,-637,-1333,-1222,-942,-1236,-425,57,207,1173,1565,1705,1231,1024,1149,946,
    1299,1178,473,1782,1743,53,-434,-753,-1806,-3164,-1318,-512,-628,-584,-376,913,
    -541,-758,-980,-932,-1425,-560,-801,-850,227,-1318,1086,1328,1647,1608,1797,2468,
    1724,2420,1425,444,-62,-768,-1367,-1125,-1333,-1545,-1594,-149,-256,400,-468,-1140,
    -1391,-3391,-2130,-2154,-1932,-2425,-2207,-169,-130,-516,-1270,-632,19,-975,1695,-106,
    125,1048,-1111,-425,-82,-328,328,1855,2130,3265,2753,3893,3371,1584,1173,-695,
    -1357,-1251,-1038,-1628,-1835,-1922,-1787,-835,-1429,-695,-695,-729,72,-1115,-376,-314,
    -1666,-628,-57,-144,-125,917,850,932,1652,1714,1797,1743,2111,1458,1396,1507,
    1227,-24,-1072,-1811,-884,24,710,173,-536,-2019,-2835,-1971,-2135,-1342,-1241,-434,
    1256,367,-1086,-497,-1946,-1628,-449,38,371,589,739,739,1140,2613,1942,178,
    1531,1777,1082,1589,2454,1724,1676,2521,1652,1429,2468,1545,1405,14,-62,-458,
    -1178,328,-1260,-1246,-1227,-990,-603,-2217,-2019,-2541,-3173,-3227,-1734,-1053,-879,-628,
    -2057,-1101,-468,-1149,-400,-222,-816,-342,-801,-473,753,-96,376,1729,1420,2130,
    1053,120,420,661,1173,1338,971,647,801,28,169,439,-38,-183,-1314,-2652,
    -2811,-932,-1449,-1164,-516,-1115,333,-410,-425,96,801,318,43,927,2381,1270,
    415,1294,1333,2053,1352,685,222,-289,-130,256,-536,-212,-512,-420,-400,-1932,
    -2082,-1623,-1666,-1458,-1120,-217,260,-555,-628,82,-830,-859,323,690,1821,956,
    792,-478,-956,314,1845,2859,3898,4028,2642,1550,1188,-265,-821,628,1391,2140,
    1376,2106,-376,67,628,-318,207,-705,497,-473,-82,-28,-48,410,-821,-850,
    -1830,-1188,-2111,-1526,-304,-1507,-1425,-652,-207,-135,835,1101,869,758,381,458,
    1082,2603,2599,1734,1492,850,-342,-468,9,-111,787,1743,2777,1879,492,-1217,
    -1415,-2618,-2285,-1526,222,1280,231,487,-512,-1251,-1367,-260,-971,-787,-53,-1144,
    -893,-512,-671,-125,531,77,-299,-618,-352,-154,101,144,657,2637,1743,1579,
    1869,1101,1314,1652,-9,275,-526,-1270,-816,-2333,-1845,-603,-1294,-1280,-458,-478,
    -705,-1608,-1173,251,173,-77,458,449,318,1444,1724,-371,-589,-236,-917,-1067,
    -917,-246,-217,-256,1270,1053,666,-458,-1024,-516,570,1690,1478,1265,415,-671,
    -1135,-990,-323,289,1014,1120,724,1734,357,-1048,-821,-1333,-487,-178,-159,-579,
    178,405,-1410,-1048,-1149,-502,-579,-1903,-1164,-212,207,681,357,-212,618,1130,
    695,2289,1908,1285,1888,1826,1386,1217,1294,-661,-565,-323,425,454,-9,-260,
    -1130,-850,-1632,-1608,-1434,-1937,-2362,-1487,-314,227,86,584,1371,1024,1149,695,
    753,1338,-202,-724,-222,-212,-154,43,-338,-1285,-1217,-1289,-338,-685,-898,-144,
    -487,-323,309,487,-106,415,371,-695,-236,-439,-748,-400,-821,-729,-38,-299,
    38,86,314,1173,1671,1864,1787,135,-541,357,-946,-589,-473,-9,521,-275,
    449,415,125,-816,-782,-946,-1135,-173,173,391,1270,1473,38,198,77,183,
    -657,-497,82,53,294,879,516,-149,-251,-328,-236,-77,903,753,1826,1371,
    314,376,154,106,-125,-753,-473,-212,-294,637,270,-96,-53,884,1164,-149,
    -502,-227,-130,449,62,169,140,-608,-966,-874,-966,-1304,-1512,-855,-130,-1140,
    -671,-671,-888,-637,-367,589,637,202,623,507,-159,671,797,-169,-140,-164,
    280,275,-178,-657,-96,608,381,599,681,995,758,782,888,1024,1004,917,
    1212,903,1236,806,1439,487,0,62,-429,-1241,-2178,-280,753,-227,-753,-463,
    -1062,-1183,-1396,-1956,-1850,-1700,-1830,-2004,-1371,-454,-1314,38,270,-178,830,1371,
    1473,1637,1840,1256,1241,1980,2323,2299,2971,2231,1995,1628,560,-28,-584,-676,
    -231,-1004,-62,183,-188,-729,-19,-603,-1483,371,-1217,-932,24,-908,-657,193,
    415,434,806,1140,497,1038,748,560,502,-362,-584,-579,-33,391,-53,463,
    -729,-1082,-420,-695,-961,-695,-323,-101,-251,-859,-309,-1178,-1439,-961,-705,-173,
    652,376,62,1202,787,140,19,-652,-898,-256,-342,-111,28,434,893,376,
    265,-260,787,454,270,53,-275,-96,91,1961,2125,685,826,19,-164,-289,
    -565,-1294,-1666,-1526,-2091,-1782,-1792,-2062,-2183,-2695,-748,-618,-855,96,-275,38,
    -53,159,-1000,-792,62,-183,294,1048,1106,1164,599,898,1420,816,410,28,
    -38,-357,-1487,-1507,-1570,-2000,-1729,-227,-323,318,1347,971,772,685,396,-826,
    -473,-492,-1309,-391,449,893,1101,1265,782,652,647,1000,908,879,666,463,
    990,376,-33,-357,-357,-946,-1072,-502,362,951,937,434,115,362,-420,-1251,
    -1101,-1463,-1444,-1086,-956,-526,-859,-178,-207,-173,763,753,946,879,1289,787,
    898,1531,1782,1830,1594,1806,1574,922,980,217,111,57,-434,-9,-86,-405,
    -729,-806,-637,-603,140,888,618,710,1072,251,19,-1188,-1444,-1299,-2057,-2338,
    -2053,-2086,-2661,-2666,-1942,-1352,-739,729,1531,1758,2777,3734,3067,2096,864,845,
    -323,-77,-144,-961,-396,362,685,130,-318,-164,347,391,86,-188,323,96,
    -24,-400,-1125,-1512,-768,-420,-898,-1135,-1719,-1599,-2347,-1985,-1594,-1681,-1000,246,
    516,1217,2352,2671,2009,1545,1864,1560,772,28,-159,-429,-599,-681,-314,-125,
    -101,666,125,-516,236,512,72,869,2019,1995,1845,1285,855,-256,-1082,-942,
    -951,-734,-835,-1256,-454,-178,125,-82,-579,-1265,-1671,-1579,-386,-328,-227,217,
    -246,-425,-468,-1028,-545,193,1024,1864,1753,1323,-758,-903,-801,-811,-1362,-1676,
    -1420,-1516,-932,-400,570,1149,1405,1850,1628,1985,1019,391,410,-140,33,-531,
    -1574,-1932,-1425,-1270,-821,-454,323,-4,1173,768,753,1400,1072,884,212,1009,
    -72,-483,-990,-86,-425,-1647,-1111,-1236,-1835,-2019,-2212,-1710,-159,1048,1497,1903,
    1512,613,-77,-9,159,618,1077,1376,1323,323,-256,-1792,-2376,-1594,-400,473,
    623,966,545,265,816,574,536,1391,990,1212,594,922,729,-845,-840,-405,
    86,-91,207,787,666,-222,-323,-816,-724,-816,-1072,-386,743,420,159,-589,
    -594,-642,-207,67,318,855,647,-304,-231,-613,-956,347,367,-198,-362,550,
    -497,217,603,48,1314,1975,647,-169,-922,-1545,-1859,-1386,-1251,-1917,-1545,-1318,
    -623,386,62,855,2367,1830,1212,1053,1835,932,1468,1579,705,739,763,1420,
    299,270,241,101,391,381,1241,681,-115,-1338,-560,-96,-801,695,-270,-879,
    53,985,666,241,-1053,-1454,-1289,-594,-429,516,845,-328,787,48,-178,-676,
    -260,82,106,1420,946,1608,1492,772,62,-483,-14,589,913,1695,1053,903,
    618,-1410,-1550,-975,-1613,-700,695,1033,1400,806,951,-115,1004,-149,-772,-473,
    -763,-468,144,1048,381,-908,-676,-487,-608,579,-1053,-1154,-338,-333,-391,613,
    1101,217,884,449,164,48,212,280,164,1193,396,-574,270,-86,-294,-207,
    -106,391,458,154,748,-159,-1898,-2212,-2497,-2439,-2603,-705,-96,14,463,1811,
    1106,-768,72,362,256,632,222,-241,-816,-647,-1246,-19,-4,-937,-299,-2700,
    -2217,-521,-690,-198,1014,647,705,391,-86,-144,-4,-449,-1115,-1434,-120,96,
    -260,666,1265,1125,425,932,-415,-642,-1140,-241,188,492,840,521,77,-657,
    -922,-826,-236,-304,43,-96,0,256,270,-149,77,-565,-1405,-1072,-1584,-792,
    -1120,-1289,574,342,753,67,864,874,502,1062,1227,1270,1971,2086,1256,1096,
    748,-251,57,-541,-874,-483,-855,-657,-1106,-188,270,777,-24,-38,396,-222,
    -270,690,816,338,985,1053,579,410,-816,-463,-144,468,449,-531,-323,-342,
    -405,-734,-159,415,-400,-164,570,545,613,246,-265,-1376,-1386,-1507,-1207,-560,
    -130,-9,497,458,917,980,-439,1265,386,1405,1019,-53,1792,-811,-555,-608,
    -1579,-956,-1386,-1439,-772,1057,1386,700,995,299,516,381,-1270,-1367,-1792,-1246,
    -932,-449,-570,-1014,-270,-410,-231,570,1028,705,-458,-1028,-458,-922,400,111,
    222,826,-314,913,647,-106,1159,763,599,888,299,-164,-574,-826,-1371,-1541,
    -183,-265,-608,-647,-714,299,241,130,444,429,1227,1367,541,782,806,1038,
    265,637,-280,-502,-57,-198,1077,400,753,314,-695,-541,-1149,391,826,-256,
    454,-115,-676,-835,-1115,-1599,-1149,-555,-579,-705,-333,-603,376,961,-48,710,
    801,1483,1381,1067,1251,975,1719,1270,922,1265,333,792,975,560,-91,-420,
    584,140,9,400,-24,-4,-241,4,-270,-1323,-1270,-1043,-1328,-942,-946,-1130,
    -874,-1198,-521,-903,-695,-541,-1149,-603,-685,-1135,-1024,-782,-1222,-594,478,908,
    231,777,2188,2082,2130,2004,1280,917,531,-48,-82,-38,-454,-415,-96,164,
    231,444,-14,-270,-38,154,1111,342,-362,-961,-1159,-618,-294,231,545,1149,
    1275,1405,468,-4,-743,-859,357,1024,1371,1241,1198,1067,386,-710,-531,-671,
    -280,-763,-777,67,-91,-594,28,231,72,-38,-285,-507,-299,-386,-888,-845,
    -869,-623,-714,-671,-478,193,743,241,67,855,1642,2478,2231,1657,1246,1053,
    898,-159,-811,-893,-632,-338,415,874,425,338,96,-222,-922,-1376,-1367,-1178,
    -1251,-768,-671,-1913,-2647,-3048,-2903,-3111,-2033,-1748,-1768,-1014,-183,1009,1275,2135,
    1425,1502,927,1106,859,1275,719,130,724,251,1000,975,57,-468,-400,-202,
    -768,-1188,-1178,-1487,-1169,-942,-946,-913,-1570,-1333,-1917,-2362,-1942,-2106,-1661,-1570,
    -1570,-1806,-1227,57,806,1342,1323,1468,2082,1323,2072,2115,1734,1599,1507,1700,
    1106,681,1541,1584,1444,995,690,140,599,342,-338,-1362,-1560,-1024,-492,0,
    -405,-898,-1497,-1371,-1975,-1342,-1217,-439,-4,285,531,666,1309,1140,1463,1782,
    1541,1057,270,-507,-367,-342,-541,-898,-753,-425,-458,338,608,666,990,1444,
    855,236,748,-19,-1091,-463,-1043,-1125,-661,-227,-38,468,463,734,806,478,
    1207,227,-33,560,-48,-285,763,1159,599,202,-62,565,536,589,908,1227,
    2362,2149,1734,961,202,-198,-309,-285,-33,483,-140,-787,-1473,-1942,-2502,-2536,
    -1787,-2671,-2990,-1777,-1545,-1536,-541,-227,-521,-371,309,681,579,173,613,1014,
    1260,1917,1318,647,-260,-352,-840,-1202,-1323,-743,-507,454,1797,1816,1584,985,
    734,594,468,884,859,-1024,-1323,-1975,-3072,-2855,-2202,-2521,-2111,-1550,-207,91,
    -400,38,1265,1884,1734,1429,840,-342,-782,-425,-299,-217,-222,637,386,67,
    729,869,642,154,-777,-483,-816,-1603,-1710,-1004,-376,-463,357,-362,-227,62,
    -1429,-874,-458,463,898,884,212,526,1975,1333,1241,2091,1579,1787,806,222,
    -758,-2154,-2280,-1971,-628,-154,135,1024,1632,1149,1198,1584,1120,231,768,338,
    -478,-236,-613,-67,275,367,613,231,-584,-768,-1613,-1719,-1367,-618,-77,-222,
    415,-260,-1154,-1661,-2178,-1724,-497,-444,318,932,1415,2033,3328,3053,1797,1115,
    299,-328,-294,-227,178,772,1048,106,-314,-173,-1386,-690,-323,-159,-135,637,
    1425,1231,1748,1164,-251,-289,-637,-531,-77,-4,-38,-845,-1082,-2652,-2666,-1212,
    884,1400,2314,2304,777,449,-38,144,550,492,265,483,357,347,280,-28,
    130,-188,-492,-903,-647,468,270,613,115,-400,-1280,-1874,-1454,-768,-454,-512,
    -367,-178,-386,-101,666,173,149,33,314,-120,-1236,-289,-376,-705,-178,318,
    410,772,763,1545,1763,1285,652,1106,1198,521,826,328,550,154,-77,405,
    -260,-507,-1057,-1560,-946,-1381,-96,4,-67,777,690,318,-473,-9,-603,-859,
    -9,33,376,1193,1289,971,-198,-526,-1144,-1478,-927,-1062,-396,937,2038,1304,
    1729,1589,787,-241,-231,-405,-632,-608,429,202,-623,-24,623,115,-53,502,
    67,618,884,1202,594,410,62,-1932,-2072,-1212,-2342,-260,164,-347,961,1256,
    695,584,140,-642,-429,-893,-830,-980,-357,-434,-1328,-173,386,570,1028,1086,
    1256,1516,908,-314,-405,-1251,-536,43,502,782,1299,2101,1086,729,792,188,
    -72,-545,-1270,-555,-710,-342,-323,86,-512,-314,444,367,724,19,743,135,
    -400,-811,-724,497,-526,637,536,106,512,217,-429,-1362,-178,231,72,135,
    -942,-1463,164,-492,-1710,-1695,-1043,-1101,-739,-497,-850,-1130,-1009,-1342,-193,690,
    -333,-111,-207,714,1164,840,913,893,946,256,-512,-183,-1985,-2222,-1666,-1777,
    -1724,-2130,-1048,-874,661,768,410,1111,-38,9,-111,-777,-768,-352,-405,-207,
    -400,-1830,-2285,-2584,-2169,-2227,-1545,-908,-357,541,570,1816,1966,2468,2550,1275,
    1685,1840,1130,855,381,-246,-82,-371,-816,-9,-951,-1120,449,1004,1671,2270,
    1309,932,1352,830,106,-207,-420,-816,-792,-1608,-1265,-1289,-1541,-777,-1178,-9,
    217,884,1256,1111,2449,1217,1405,1294,67,-425,-1222,-661,-314,584,845,1270,
    2657,2618,2613,1439,1004,628,-135,420,-198,77,0,-328,-1352,-1826,-1917,-1874,
    -700,685,420,-579,-227,768,632,-101,381,-318,-280,739,1275,400,478,971,
    729,-19,159,1043,487,260,1106,130,347,14,-1207,33,371,637,753,4,
    584,1091,748,1425,772,130,-811,-1855,-666,-57,227,449,207,797,671,371,
    483,-24,-724,-951,-1429,-2410,-1439,-1743,-1594,-1555,-405,565,-130,1000,526,1212,
    1376,1893,647,144,739,-468,48,115,743,642,275,536,-77,-318,-565,256,
    -246,-483,-1265,-975,-623,-951,-661,-942,-1028,-318,439,212,690,927,1024,347,
    125,-512,-299,-811,-647,-642,-966,-487,-314,270,198,-280,28,-28,-57,-33,
    -1043,-1057,-570,-67,62,-328,-898,357,429,-1067,-1082,-1850,-932,-893,-1067,-531,
    -91,294,845,1009,1386,2342,2521,2869,2487,1618,739,-579,-1966,-1454,-1579,-724,
    -946,-1391,-913,-188,106,-381,449,995,1565,2019,1743,845,454,-101,-695,-1657,
    -1570,-1033,-1714,-1492,-1521,-753,-560,256,724,-91,260,429,647,1149,1483,864,
    666,1347,1246,908,657,666,705,917,961,19,-391,-888,-2265,-1690,-1618,-1140,
    -487,-758,-386,-483,-661,-1033,-260,-816,-801,-666,-536,-347,236,-24,-545,-135,
    400,855,19,516,275,193,91,251,589,531,323,217,1159,1019,391,425,
    342,285,859,1198,652,-222,169,-792,-1946,-1531,-1550,-560,-545,405,1328,922,
    1874,1217,1280,826,-120,-106,227,-628,-980,-608,-1028,-763,91,613,149,405,
    -420,-710,-473,-333,289,574,-304,-1188,-922,-1328,-1497,-1613,-1396,-1077,-333,-222,
    502,468,386,1729,1014,294,-652,-473,-251,-202,661,1285,1111,888,913,579,
    183,714,19,-62,1062,463,-652,-946,-357,-400,-1227,-347,-299,-391,-236,-347,
    -468,-753,-82,-96,-835,-695,-1053,-2000,-1086,-1545,-980,347,-256,-1565,-908,265,
    555,719,574,1449,1415,1599,2024,1473,990,458,289,801,1067,241,526,657,
    444,-396,-768,-178,-111,-647,-753,-956,-1333,-937,-140,14,323,400,-589,-57,
    -318,-154,594,-251,-386,-28,-193,125,1154,690,492,946,1342,1700,1371,971,
    603,1289,874,753,1169,1260,560,217,67,-62,43,-304,-497,178,1067,719,
    676,188,-309,24,48,-811,-2154,-2009,-903,-1429,-2004,-1434,-1599,-1362,-961,-1009,
    -1270,-811,-67,531,1410,864,850,1753,1603,1082,357,434,859,-115,-120,202,
    352,135,570,-202,-719,-289,-705,-483,48,845,-77,-681,173,-603,-1251,-1198,
    -1149,-700,0,270,-111,125,135,294,202,-304,-265,212,323,502,410,342,
    806,1241,1772,2159,1647,1685,1917,1120,1507,154,-772,-922,-473,-410,-1265,-632,
    -1338,-386,-376,-1222,-1280,-1589,-748,-1033,-1101,-637,-942,-1367,-1014,-550,-251,135,
    91,217,-352,-183,-429,-787,-560,-91,-222,-333,1043,1492,1826,2376,2275,1710,
    1120,1246,1280,275,241,164,-164,217,516,-173,-637,-937,-420,33,-130,62,
    -816,-386,-599,-473,-898,-1347,-1314,-1067,-652,-48,101,-483,-154,787,1275,801,
    975,-217,-4,449,-347,-792,-1811,-1719,-652,222,183,454,-270,-821,-483,-1048,
    -1115,-1376,-1198,-458,48,24,492,763,1251,1135,1062,159,719,1231,1410,1294,
    1057,531,884,821,454,932,-338,77,512,-265,-492,309,-671,0,207,-487,
    -700,-405,275,57,-531,-1149,-1753,-1560,-1057,-1521,-1159,-1043,-1140,-1410,-1241,-980,
    -1768,-1256,-541,-845,-149,671,125,1478,1521,589,801,1140,618,869,850,-806,
    -816,-898,72,1328,1420,1613,898,777,439,454,758,347,990,676,275,57,
    -24,-48,-618,-1111,-2371,-2082,-922,-603,1396,1415,1067,1821,1285,91,990,724,
    -323,371,415,183,797,1309,434,217,449,314,763,719,193,-144,-845,-1270,
    -980,579,1608,1429,1318,695,38,-1111,-1613,-1666,-628,1004,884,1231,-400,-1458,
    -2140,-3362,-2502,-1599,-671,545,487,-347,-772,-1212,-391,483,1743,2835,2579,2033,
    980,333,478,439,1173,961,-555,-1246,-1318,-874,309,1135,1342,913,855,850,
    1463,1386,1140,1661,468,642,149,-695,-951,-1125,-642,468,53,-1275,-2541,-2246,
    -1458,-797,439,956,-961,-1246,-1570,-2057,-1314,-2647,-927,294,1053,309,-125,492,
    -850,-966,-57,1048,507,420,671,811,642,1024,260,748,2053,1521,2289,1449,
    1067,478,144,801,202,-714,-985,-1173,-1632,-1371,57,1531,2154,2420,1830,1231,
    449,-371,-154,-260,82,-714,-777,14,38,-864,-1053,-1323,-270,1425,357,28,
    -685,-178,-352,-1777,-1222,-1222,-1178,-2019,-2198,-980,-1743,-826,-207,-217,545,-178,
    396,-53,932,2038,1241,1632,1236,739,541,666,-661,-681,33,111,661,-594,
    -618,-173,-507,-971,-227,787,-53,173,-111,-101,207,280,154,376,241,-1028,
    -1632,-1386,-468,231,-86,826,1256,855,690,719,328,289,913,367,246,-560,
    -1294,-898,-666,-328,-1454,-1149,-400,67,1077,951,884,492,-362,-468,-33,-1463,
    -1338,-1376,-874,338,1106,439,-565,-734,-995,207,748,550,-43,-743,-1183,-410,
    -903,-628,-1246,-338,1106,526,1666,913,1149,1260,241,333,1193,1265,1913,454,
    526,188,-830,463,1169,1550,-246,-1072,-690,-714,-613,-748,82,91,-405,1164,
    342,-415,521,169,574,318,-507,-386,-1821,-1362,-971,-1676,-1463,-1391,-1425,-951,
    294,946,53,217,439,-835,-251,-289,-38,96,-96,328,294,120,212,-159,
    927,1227,62,270,4,149,-478,-338,415,685,869,1062,1256,1024,1212,1183,
    623,1439,1101,1019,777,565,473,-434,-1362,-444,-632,-859,-787,-903,-1000,-1676,
    -400,748,318,-956,-154,304,913,608,309,-246,-502,526,1077,782,-62,-405,
    314,338,-280,-806,-990,-1188,-1449,-1526,-545,-323,618,1000,439,772,111,-415,
    -599,473,1608,637,777,1217,478,48,487,908,845,719,550,-19,-449,-458,
    -275,-913,-1270,-932,-956,-439,-33,782,323,995,1014,1038,1057,-400,-270,-362,
    -1106,-758,-62,-91,-1719,-2371,-2067,-1830,-1483,-1294,-1439,-1328,-695,246,884,1091,
    1400,1371,439,449,1193,975,777,758,357,57,-173,-19,811,1574,1937,1231,
    724,-77,-429,-381,9,-323,-574,371,-309,-256,169,-82,-72,285,-130,-787,
    -415,-579,-231,-19,-28,-227,-855,-859,4,-91,-1140,-1425,-400,-473,-352,-256,
    -19,483,-188,811,898,594,710,-169,666,391,-855,-28,169,748,1217,521,
    1603,1280,-4,-178,-270,101,-67,-236,-1777,-1376,-589,-980,-685,9,913,362,
    1086,734,-188,-603,-328,130,-304,38,256,53,-429,-690,-1125,-758,-1497,-1299,
    0,-9,222,246,507,1096,1584,908,130,463,-347,-1014,-850,-623,-763,-545,
    -231,661,507,72,-623,-951,-898,-1425,-1251,-454,376,-48,173,594,1154,526,
    -202,444,1033,1072,536,304,-463,-468,-391,-1338,-1357,-787,198,246,231,1318,
    1289,386,454,0,-24,-439,159,386,-43,-72,-207,-739,-1028,-555,-1004,-859,
    275,705,1212,1714,729,-671,-657,-758,-652,-1246,-236,164,-473,879,763,1169,
    932,111,91,202,463,323,444,913,236,400,376,-724,-1207,-705,-1347,-908,
    -797,-777,-270,439,502,1241,1362,371,420,217,560,-154,-850,-661,-545,-521,
    -463,-961,-1096,-623,188,0,48,937,-62,86,1463,2318,2024,690,758,1140,
    753,164,579,198,1178,1797,1024,806,541,-405,-951,-1000,-1328,-1821,-1801,-2091,
    -2135,-792,-1130,-555,-43,125,101,-362,-164,120,458,782,555,328,516,280,
    816,376,265,135,-57,-77,-236,96,67,120,-449,-449,241,338,-207,-323,
    565,946,719,130,-28,222,120,-173,613,483,628,603,405,159,-86,376,
    657,685,371,458,28,91,-357,-140,-661,-536,-188,-497,-1169,-724,-342,-429,
    33,188,367,-265,-333,565,478,-236,-826,-1048,-1975,-1251,-550,-473,357,555,
    1159,724,434,647,-565,-82,-710,-1830,-294,-352,-729,-193,-695,-961,-299,-816,
    -743,-362,1352,1130,1270,1531,1381,1990,603,251,454,135,560,922,594,198,
    449,-222,-729,-565,-531,-618,-1072,-1772,-1487,-1285,-845,-961,-599,299,-130,1009,
    777,763,806,48,154,864,681,763,758,202,-231,-574,9,-1009,-806,-425,
    -1425,-1647,-1425,-1101,-951,-420,487,642,367,338,429,-429,-971,-342,-106,526,
    386,-347,-280,-565,4,154,425,309,-294,207,-212,-541,-28,14,-222,-193,
    391,1352,1169,1690,1830,1589,1183,743,705,-82,-613,-584,-985,-256,-792,-231,
    -246,-1111,-434,164,603,140,91,-72,599,173,-603,-1004,-937,-1072,-1734,-1299,
    -1260,-1062,-574,-1260,-1333,222,454,164,178,188,1053,1618,1415,1429,1685,690,
    434,86,425,951,357,1043,1178,1391,1507,526,-700,-1434,-946,-463,-342,-927,
    -729,-753,-700,-241,-386,-1169,-1193,-681,-772,-782,-425,0,14,9,314,748,
    140,342,1000,570,454,734,1280,1913,1642,2062,1386,154,72,-705,-207,198,
    -14,309,367,188,-33,367,-338,-748,-405,-425,-1014,-1487,-1231,-294,-125,483,
    1671,1140,555,-120,-768,-657,-9,-690,-700,410,608,106,67,652,618,323,
    492,1207,1004,908,1618,1695,1782,1743,1405,816,-130,-855,-589,-710,-420,159,
    371,-710,-1637,-1758,-2130,-1681,-748,-24,-106,231,299,758,1091,724,193,-9,
    19,550,-188,-652,-275,24,637,681,241,231,328,57,-434,-352,748,1140,
    917,1531,1193,1024,555,-497,-695,-1444,-1903,-1797,-386,608,405,594,425,-806,
    -792,-1391,-1632,-1652,-1927,-855,-391,-188,-328,-492,-1057,-1067,-739,4,816,811,
    526,77,-1140,-1521,-710,-149,1449,2342,2429,835,-309,-1492,-2159,-1657,-1014,-985,
    -468,-376,-782,135,787,1217,884,1038,1352,676,927,1347,739,342,-415,-33,
    -318,-695,-188,-38,690,304,135,-700,-792,468,541,657,1014,1053,608,816,
    115,-753,-338,173,478,1062,700,545,-671,-1164,-570,-685,28,-72,-487,-376,
    -903,-753,-144,-28,1806,2202,2135,1700,579,-96,125,739,884,739,-4,420,
    492,473,222,884,483,-227,-526,-1111,-1454,-507,178,-357,-57,545,-1338,-1840,
    -1690,-1415,-1178,-1845,-1004,-975,797,314,9,-318,-946,-265,-884,-835,-357,-468,
    -478,-623,-594,222,169,91,140,-82,555,589,1212,1434,1062,1608,1280,1352,
    1371,1111,487,478,270,-328,265,-386,-937,-3386,-3164,-1898,48,2048,2381,2589,
    1033,-1106,-1922,-1719,-2091,-927,-342,-806,-1120,-1473,-1294,-946,-1024,-502,217,772,
    9,-560,840,497,381,222,-661,-1004,-1845,-1507,-695,140,821,2231,1714,975,
    1275,1695,1927,1444,125,483,623,159,352,338,560,545,-82,-748,-1173,130,
    333,9,43,-830,-1599,-1637,-1661,-1444,-507,367,1202,2275,1637,1028,1028,-666,
    -449,-516,-478,-82,-367,188,410,-463,-72,-4,362,429,507,888,483,347,
    82,-864,-637,-594,-1541,-38,574,0,144,-130,314,-212,-560,-1183,-1536,-1198,
    -618,-927,-371,396,227,1086,922,705,758,690,294,826,637,608,478,135,
    811,217,-72,183,942,1454,888,705,922,797,526,-579,-555,-1062,-908,-188,
    -1033,-135,33,-729,-1125,-1545,-1468,-1149,-1531,-1149,-599,96,676,14,154,1038,
    647,1135,1004,1545,1695,869,217,439,299,-743,-555,-753,-652,-1434,-917,-497,
    -1188,-724,-48,-96,188,710,1053,1299,908,357,-101,-748,-618,-483,164,801,
    193,584,719,681,536,154,294,584,-545,-72,946,1000,512,-212,-850,-1256,
    -164,657,1028,859,1106,1115,1082,739,-478,-125,-82,-1309,-1009,-1024,-1115,-1202,
    -768,270,946,801,1362,1246,1260,1328,1028,574,434,251,-386,-144,-318,-222,
    -9,115,405,33,-106,-705,-1391,-1043,-1115,-429,-1038,-1231,-1198,-1207,-835,-1405,
    -1632,-1937,-995,-371,-869,-454,-425,-135,-299,-371,-695,-932,-130,-62,-347,429,
    28,-632,-53,-91,-130,797,1125,1347,724,589,1135,1038,492,579,995,1550,
    1874,1400,1299,497,724,362,-463,-1130,-1082,-695,-1077,-1125,-734,-1125,-937,304,
    507,294,-405,-806,-695,-714,-1033,-458,-217,-149,144,53,-415,-1193,-367,-231,
    352,594,845,1536,1222,1106,1734,1811,1579,1700,797,154,-53,-835,-942,-903,
    -990,-1140,-961,53,434,642,-14,-492,-91,-135,-82,-367,-391,-473,-106,-347,
    -468,202,-96,-33,-652,-434,-260,57,1096,-53,294,463,-111,-33,-990,-1217,
    -797,-478,-714,-236,584,565,347,811,850,43,299,-72,-405,-294,-521,-1454,
    -1309,-1463,-1763,-1666,-1739,-859,-342,565,589,33,24,144,207,178,-159,-294,
    222,632,782,671,502,927,1483,1231,1125,613,454,1202,497,28,1077,521,
    -516,178,-618,-971,-299,-9,-178,28,-207,386,574,-434,-212,-623,-932,-507,
    -637,381,599,420,859,362,294,961,512,-328,-96,-202,-164,497,338,1178,
    1299,642,966,212,-120,-48,-381,-681,-222,-589,227,632,700,-260,-869,-289,
    -971,-700,-478,-111,-96,318,647,309,536,439,-473,-531,-584,-908,-318,-420,
    -67,-96,28,144,-362,-24,-72,357,193,125,1062,1560,1632,990,975,980,
    -328,-309,-159,-444,-256,-318,-169,115,328,-304,-705,-565,-724,-932,-1280,-1381,
    -637,-685,-1212,-1913,-2594,-1502,-1275,-1183,-173,-19,101,420,454,478,850,710,
    396,193,323,1009,1507,1111,1454,1632,1410,1144,801,714,391,72,-275,77,
    -193,43,-120,-603,-270,-483,-251,338,1338,1516,1318,879,603,415,304,144,
    -86,188,77,-207,-579,-1632,-1893,-1719,-1314,-652,-589,-468,-473,91,106,-82,
    -352,-516,-289,-96,28,-502,-473,-386,-125,-270,-265,-236,14,169,130,913,
    937,1396,864,666,1072,971,676,618,565,391,893,826,371,-227,106,294,
    164,188,-198,-531,-449,-222,-246,-768,-971,-463,96,-77,-1111,-1521,-1526,-1628,
    -1695,-1130,-1666,-1830,-1270,-1260,-888,-739,-724,-91,144,806,386,183,289,24,
    -62,-67,-62,86,1048,835,1019,1458,850,1231,1028,608,685,980,710,198,
    637,879,396,859,637,289,231,-676,-647,-695,-565,-439,-729,-835,-521,280,
    -48,-753,-178,-323,-690,-516,96,671,314,67,425,444,130,768,613,236,
    111,265,1352,492,652,995,671,425,130,101,251,38,328,758,990,545,
    53,-410,-333,-386,-289,-251,-376,-516,-212,188,309,241,-323,-236,-1091,-1236,
    -516,-729,-642,-101,217,420,347,463,801,628,217,-130,-270,289,62,125,
    -9,149,304,-67,9,-541,-647,-599,-256,657,888,497,555,135,-106,-516,
    -420,-487,-463,-72,19,652,864,434,333,-246,-231,309,256,710,458,463,
    -19,-806,-1028,-772,-1183,-922,-1265,-1333,-82,256,-120,-207,265,816,584,-289,
    173,439,-497,-898,-507,-101,-212,-314,-449,-826,-1038,-1009,-632,-719,-140,101,
    507,806,468,787,637,951,710,724,362,-594,-497,-212,-367,-719,-512,-623,
    -173,9,-202,-82,86,294,135,512,202,541,758,396,405,154,497,115,
    251,652,497,333,-77,-67,43,526,893,193,-57,333,570,77,-285,-77,
    -545,-164,-304,-613,-212,-82,-410,-623,-86,314,164,111,77,106,144,-396,
    14,888,1265,772,801,555,657,231,-758,-599,-565,333,120,473,468,937,
    700,314,159,-468,396,24,-859,-400,-458,-618,-439,-439,48,-792,-294,-637,
    -1140,-28,-251,700,1009,1772,1449,251,579,-671,-492,-1144,-874,-753,-816,164,
    -193,-115,-362,-763,-483,-410,275,-541,-946,-391,222,816,198,830,164,-188,
    560,173,227,309,323,478,729,1067,599,1019,956,1183,1144,1111,975,743,
    -43,-599,-734,-1053,-444,-487,-516,-125,82,212,444,-140,705,193,212,164,
    -72,-231,-497,198,-502,-724,-1130,-1246,-1676,-1913,-1140,-724,169,859,1260,1304,
    840,541,14,-57,285,82,463,-241,183,-9,106,710,710,1125,111,565,
    536,-439,48,159,347,618,995,666,236,-154,-608,-294,-1285,-1057,-1019,-1719,
    -1811,-1492,-1265,-386,376,879,792,855,386,-140,-207,-396,-362,-48,212,-9,
    -681,-908,-1101,-1256,-830,-816,-246,-14,507,946,173,77,-202,763,719,294,
    227,-415,-454,-560,-753,-458,-120,-207,-376,-415,-154,-188,801,1159,1966,2019,
    893,1169,207,154,623,497,594,-169,-130,318,797,637,1217,1328,782,1318,
    72,507,1415,739,739,-570,96,-951,-212,202,-285,758,115,-545,-362,-289,
    -1024,371,183,-608,-1362,-1724,-2352,-2082,-1391,-1043,-584,-594,-1227,-782,-1260,-1188,
    -1304,-246,-115,-429,1115,33,-367,9,-444,-227,-57,178,1265,1159,1666,1628,
    719,338,-178,-434,-198,130,135,183,458,512,1405,1038,-111,24,304,-251,
    -328,-937,101,14,666,434,-637,-507,-1260,-1879,-1270,-531,251,217,555,-222,
    -869,328,-357,-454,207,574,-743,-821,-444,-478,-371,-198,391,579,410,323,
    1057,1082,429,-352,-1057,-1628,-82,-14,-647,333,212,-294,19,-256,202,917,
    526,425,367,241,-91,82,-241,-82,236,193,-285,-140,516,985,937,1555,
    1917,2352,1086,1531,681,270,1323,439,-19,-478,-256,-53,-840,-729,-1579,-1850,
    -1318,-1198,-444,-734,-623,-241,-231,-830,-425,-884,-555,91,-72,-169,-550,-584,
    -120,91,53,1270,850,48,-193,-33,555,1507,1082,1053,570,-106,652,618,
    362,-821,-299,265,28,787,1086,893,231,-222,-106,-33,-318,-507,-342,-57,
    -536,-748,-526,-942,-714,-613,-917,-874,-570,352,801,560,676,603,130,309,
    637,-67,381,173,-202,-304,-328,-1053,-927,-1004,-917,-570,-236,-294,-420,154,
    -53,-77,72,-893,-864,-241,-304,-48,256,468,280,270,173,-492,-149,-376,
    82,1077,1212,1072,589,9,-173,-357,-149,154,-120,-260,-270,48,-516,-72,
    159,439,845,-318,-594,-1487,-1613,-545,-338,217,-120,-386,-289,521,101,-328,
    96,202,67,816,144,62,473,198,115,-135,391,164,-140,-381,4,202,
    -173,512,618,555,299,-565,-314,-618,-352,212,-1144,-454,130,82,545,-714,
    -251,579,28,492,811,661,608,1391,584,777,1077,922,869,449,913,541,
    391,444,1183,743,734,338,-328,-14,-521,-768,28,-125,-304,-410,77,753,
    536,77,-507,-661,-830,-584,-202,-318,-72,-449,-555,-1289,-1115,-671,-1062,-623,
    -19,-159,603,545,806,888,260,961,4,120,724,492,541,507,521,-149,
    -676,-473,-647,-314,-149,318,48,323,748,309,222,376,-14,125,-38,-299,
    198,487,724,285,154,-91,-449,-169,-19,-444,-647,-367,-637,-618,-1144,-454,
    4,77,594,-135,-420,-888,-1120,-603,-753,-164,-14,-33,-188,-487,-357,43,
    391,62,125,198,193,594,550,487,946,676,1289,1231,1072,1033,463,202,
    115,309,-111,-681,-4,342,115,169,729,193,376,309,-193,-444,-821,-1198,
    -1521,-1555,-1579,-990,-1231,-1545,-1463,-1502,-1130,-256,19,86,217,169,714,724,
    966,893,666,1265,1352,1241,483,125,-280,-400,-338,-323,91,-111,-159,-270,
    -280,188,173,289,265,217,-111,231,285,-28,608,724,647,555,439,101,
    -376,-864,-850,-859,-584,-425,-270,0,-357,-53,183,48,-14,323,632,652,
    342,106,-188,-483,-304,-550,-492,-830,-1444,-768,-1323,-1376,-1357,-1202,-425,-681,
    -33,159,603,405,0,1096,1400,739,966,1231,937,763,787,285,859,951,
    966,415,-48,67,-758,-328,-1014,-657,-28,-159,202,748,1144,700,241,-193,
    -792,-1323,-1328,-1294,-1285,-1299,-942,-671,-661,-666,-908,-492,-198,-893,-681,-193,
    24,125,512,864,149,-241,106,115,-497,-565,-623,-357,-159,57,-236,-463,
    -560,-550,-347,-115,-497,-227,-28,-265,222,454,231,125,367,541,980,541,
    570,821,386,24,-265,550,280,285,483,328,454,-188,43,333,792,772,
    516,-48,178,410,260,-48,-212,48,328,-304,-217,154,-183,-405,-1439,-1478,
    -705,-550,67,681,589,589,53,-280,-294,-429,-14,82,289,724,705,1202,
    1149,927,845,391,376,-67,9,739,285,570,1019,681,405,57,159,289,
    43,-207,502,961,666,439,246,188,-193,-507,-579,-478,-270,-502,-38,516,
    913,657,642,550,565,357,-893,-927,-966,-917,-637,-884,-1004,-386,-62,53,
    270,792,367,188,971,386,159,135,-280,-115,-14,-362,-734,-1304,-985,-246,
    -531,-198,-241,-86,492,159,-314,-193,149,-154,-555,14,222,628,410,376,
    613,338,342,-149,-265,183,-82,-275,222,0,-57,444,246,198,516,661,
    449,439,830,405,-4,-144,-628,-618,-835,-700,-864,-734,-270,-521,-594,-821,
    -584,-797,-874,-855,-227,-405,-256,67,217,792,603,787,603,357,743,-342,
    -57,130,-140,449,135,-555,-753,-811,-657,-270,-222,159,381,927,1309,1714,
    1222,323,357,149,-304,-512,-275,-86,183,-154,-149,458,106,82,-48,198,
    115,-43,120,-33,217,367,289,193,-77,-96,-323,-550,-333,-164,-314,-159,
    347,164,14,43,-405,-314,-285,-797,-681,-661,-705,-850,-816,-193,-164,425,
    280,-521,-202,-294,-198,328,690,623,1028,1294,932,850,705,77,-246,14,
    415,594,-9,-82,67,391,285,144,560,719,14,-53,-347,-1164,-1169,-753,
    -512,-434,-328,24,28,-159,-14,-323,-492,-1106,-1521,-647,-309,-526,-38,9,
    -120,-38,-362,-632,-140,125,280,473,579,-338,-507,-309,159,391,-458,-96,
    77,48,429,275,328,951,797,536,454,502,371,-304,-560,-236,-231,-589,
    -545,169,1053,1280,657,647,1140,599,391,512,178,169,652,830,507,222,
    323,82,-169,72,144,-193,-415,154,415,0,24,-169,-164,53,-82,-38,
    -367,-613,-444,-420,-560,-821,-874,-768,-917,-826,-458,-140,-275,-144,362,135,
    38,-140,-202,-140,-338,-618,-806,19,608,1091,695,685,106,193,937,352,
    48,-101,-43,125,289,140,-338,-502,-714,-830,-574,-1265,-1091,-328,-207,-57,
    434,314,270,594,299,304,-62,-420,-280,-1019,-434,299,241,159,188,-275,
    -536,19,-541,106,661,1207,869,1033,1797,922,1202,1246,555,24,-922,-1140,
    -1265,-681,-357,-173,570,367,227,-429,-458,-536,-695,-376,-289,-101,154,439,
    792,1314,1613,1405,1594,1434,1362,835,942,913,381,719,613,289,-72,24,
    96,-618,-671,-850,-995,-666,-681,304,246,67,-285,-661,-507,-835,-1004,-1251,
    -956,-246,-560,-1135,-405,-338,-521,202,386,-106,-106,-14,-333,309,666,164,
    38,309,246,173,159,-560,-768,-144,-212,48,-198,9,864,753,888,299,
    -33,-676,-531,-449,-647,-48,-1043,-637,-608,-946,-661,-932,-449,-739,-198,362,
    227,304,956,1661,1125,908,260,-396,-657,-657,-589,-642,4,444,903,898,
    657,-164,-898,-608,-913,-772,-908,-874,-903,-1038,-792,-1333,-1352,-739,-1115,-956,
    -971,-1265,-454,758,502,826,1144,-24,67,-24,-251,-72,-526,-400,526,1043,
    1009,613,541,-130,-270,96,265,400,425,-115,342,753,371,512,835,835,
    845,294,-135,-342,-628,-739,-908,-739,-884,-816,-304,38,9,-67,-454,-980,
    -1381,-1096,-381,473,1323,1086,260,-937,-1038,-1000,-1367,-458,942,903,1164,1130,
    579,608,33,-53,57,125,-425,-463,371,-178,-135,53,-386,-318,826,1130,
    1188,1797,260,-328,-782,-120,-265,-144,188,96,183,115,-38,555,657,217,
    -67,487,1019,270,-347,-864,-1574,-1280,-86,-149,333,768,62,574,647,-125,
    541,1043,608,1009,1033,-632,-275,-468,-888,-507,-222,-362,-33,193,-347,579,
    314,-541,-357,-53,19,106,425,-260,-318,-386,-115,-82,-381,-516,86,521,
    115,-415,-67,-62,483,550,-685,62,536,-589,130,545,-217,222,743,719,
    439,338,256,202,-289,-48,304,144,144,299,-24,57,-632,111,980,381,
    903,531,381,429,975,555,19,-183,-512,-410,314,391,-1207,-1111,-1236,-1285,
    -1845,-1695,-845,14,-183,-178,-454,-473,-48,-772,-299,159,425,574,811,396,
    541,342,-985,-903,-570,-801,-864,-917,-53,333,-454,-82,-82,38,212,1415,
    1463,1410,1212,111,154,169,1212,285,304,724,468,342,-164,-371,502,1806,
    603,154,120,-478,-806,-1130,-1193,-444,33,-400,-381,-265,-1251,-1294,-531,-1657,
    -1062,-101,72,415,115,-82,-256,-492,236,144,574,1555,1067,400,164,212,
    33,-652,-62,-975,-1014,-289,-169,207,-362,-1009,-541,-173,-222,-53,57,855,
    729,937,323,270,594,314,222,927,487,478,-120,-787,-797,-1217,-1159,-1512,
    -932,-381,-28,309,333,545,1106,1724,772,270,304,-386,-603,-425,-502,-830,
    -1062,-657,-1115,-1642,-2009,-2178,-1483,-1434,-323,212,806,1444,1173,473,1053,1202,
    318,570,309,-289,671,1077,-376,-425,-1207,-1516,-714,-231,-1038,-584,33,-169,
    347,86,632,347,618,371,338,956,657,256,623,714,526,942,1000,864,
    724,270,115,-241,-202,299,-144,-106,-531,-304,-463,-371,-14,-314,77,-570,
    -318,-57,-164,251,420,869,1280,478,217,748,1009,806,106,4,352,922,
    797,1183,961,4,-62,-371,-743,-512,-797,-1227,-739,-159,463,806,1444,1792,
    1681,801,352,507,227,48,-545,169,429,-309,-545,188,1024,671,782,589,
    376,33,-280,-367,-246,154,681,198,-270,463,-352,-236,-265,-429,-333,-521,
    -381,-550,-743,-1256,-1130,-830,-632,-618,-637,-729,-739,-579,-1149,-1173,-835,-676,
    173,550,-24,101,666,347,444,695,352,463,884,850,724,1275,1497,1000,
    1260,743,328,-4,-521,-371,-685,-579,-772,-946,-236,135,-410,-526,-690,-338,
    -333,-840,-1072,-845,-371,-33,140,246,584,169,463,-173,149,1072,536,835,
    632,898,777,690,371,164,53,-516,-183,144,-260,-729,-294,135,304,-516,
    -381,-246,-140,-265,-420,-734,-352,512,550,541,314,381,-19,-222,-333,217,
    371,748,9,-352,-135,-589,-835,-772,-869,-908,-371,-487,318,193,28,299,
    212,67,-140,-178,111,-62,-516,-256,-342,-584,-352,-961,-1202,-1149,-719,-77,
    -48,541,1429,1603,917,439,231,169,275,265,275,115,618,647,-265,-410,
    -710,-719,-811,-347,-342,-454,-347,-357,-826,-859,-589,-560,-270,183,193,-222,
    154,111,-144,-149,-792,-1178,-830,-956,-1579,-1053,-855,-1024,-207,202,429,1570,
    1603,1314,1376,1294,1033,560,714,637,352,67,-24,-256,33,-579,-1135,-1415,
    -1222,-850,-106,357,347,724,314,14,198,86,-314,-478,202,487,874,666,
    550,454,0,-173,159,386,169,251,550,536,483,362,-227,-275,-782,-647,
    -115,-38,-748,-241,28,-338,-62,144,-14,-487,0,169,318,971,666,845,
    1019,695,381,154,-183,-169,-444,-1275,-985,-1135,-1265,-806,-830,-410,-463,-159,
    149,-57,400,507,743,632,449,676,169,33,507,782,521,256,164,-149,
    391,594,410,657,444,512,-72,-623,-603,-845,-473,-217,57,589,425,246,
    -24,-304,14,-169,-77,487,425,565,222,-140,86,-376,-260,-492,-130,62,
    -512,-130,410,613,492,420,705,386,231,43,-845,-483,-700,-671,-661,-739,
    -434,-734,-439,-304,246,584,758,801,859,531,869,1362,903,574,328,458,
    280,734,753,101,666,246,429,144,-280,-9,-371,43,-270,-294,-188,-280,
    -816,-1111,-917,-1125,-1024,-1111,-1246,-468,-154,135,62,-67,400,115,-338,-227,
    -198,-618,-685,-565,-468,-9,-318,-202,111,173,144,-77,53,545,642,463,
    362,328,758,903,589,405,135,-101,-376,4,260,318,-91,-386,77,-410,
    -478,-637,-1265,-777,-318,-719,-420,-608,-729,-555,-855,-942,-473,-183,-164,86,
    246,574,676,294,280,270,0,-57,-376,-405,-342,-342,-463,-642,-299,-260,
    -130,-178,67,753,753,801,1212,772,101,202,-86,-405,-541,-932,-492,53,
    111,478,869,386,222,-28,-28,38,183,420,526,-115,-178,246,-135,9,
    -391,-265,4,227,898,347,637,1033,888,444,270,169,-217,-671,-845,-772,
    -724,-840,-521,473,429,304,429,231,135,-120,-550,38,309,444,420,502,
    594,294,-188,-4,-367,-309,-198,82,212,1014,1169,888,642,560,806,652,
    309,154,77,53,135,-463,-444,-613,-768,-768,-695,-642,-816,-1115,-671,-642,
    43,352,164,140,-536,-24,115,-43,173,797,454,260,671,246,-86,-381,
    -256,-227,154,135,159,159,231,111,-347,-256,-48,57,603,222,212,613,
    125,285,9,-454,-265,-125,454,391,33,-309,-260,-67,-309,-106,256,362,
    734,613,169,173,236,516,86,106,135,-280,-362,-603,-425,-666,-632,-541,
    125,318,304,782,304,550,714,589,710,661,695,555,608,289,-198,-526,
    -1014,-743,-599,-806,-666,410,106,-125,-53,-314,-584,-1439,-1328,-685,-1053,-874,
    -217,-120,149,318,130,275,-53,-82,130,-386,-642,-376,-67,-67,-178,14,
    -164,-246,-24,-260,-391,-212,-164,-115,347,4,140,-53,-362,-405,-188,222,
    367,-48,-28,96,-541,-608,-338,-96,352,618,555,743,893,695,657,241,
    120,347,125,439,48,57,516,285,449,304,768,946,734,1115,724,405,
    82,-318,-275,-86,53,67,-328,-135,-4,-294,-236,-333,-231,-154,-125,125,
    405,96,159,140,57,439,444,183,550,-111,-299,43,-251,169,-149,425,
    304,-342,-309,-434,-178,-144,-183,-241,-415,-111,-492,-613,-463,-570,-502,-516,
    -400,-246,-202,-193,-217,-531,-173,-202,-14,183,-120,318,0,-106,-342,-512,
    -135,-130,-304,-265,-53,-468,38,164,-130,285,-710,-323,130,-144,-188,-541,
    -555,-671,-850,-256,-400,-594,-531,-743,-1072,-1391,-410,-270,-106,183,400,695,
    618,695,415,410,420,82,198,159,628,579,144,106,82,125,-260,-357,
    -396,-695,-265,-347,-574,415,845,140,1043,821,101,-120,-309,-570,-468,-338,
    -579,-173,-318,381,599,632,806,328,-33,72,594,265,381,454,632,806,
    294,188,72,48,574,429,420,478,415,1154,768,362,1101,864,294,521,
    304,-135,-169,-386,-135,62,-285,-492,-1009,-898,-270,-173,-555,-434,-671,-260,
    304,-178,9,280,-154,-19,-91,-381,-91,415,-14,-758,-454,-589,-381,-82,
    57,173,9,154,111,-48,231,1024,942,753,560,483,4,323,67,-444,
    -816,-893,-710,-951,-922,-579,376,14,38,-294,-550,-507,-289,-309,-521,-280,
    -449,-685,-884,-130,-231,-62,164,-4,550,710,714,299,246,787,96,-333,
    285,347,352,77,1067,855,695,1028,719,942,608,980,599,48,96,82,
    -454,-106,-454,-357,512,-396,-545,-333,48,-333,-48,526,444,318,-497,-531,
    -975,-835,-777,-826,-526,-227,-270,405,743,801,734,415,927,444,111,-342,
    -381,-371,-338,-415,-202,-164,-835,-927,-531,-487,-72,463,560,830,1062,1241,
    1236,951,560,231,734,599,53,-28,-275,-299,-434,-628,-869,-1033,-1048,-956,
    -792,-613,-376,135,381,-43,-4,-386,-550,-768,-768,-869,-1144,-652,-855,-1048,
    -772,-913,-541,-463,-231,352,57,159,734,1067,1111,821,516,502,507,1120,
    922,236,458,628,632,685,652,154,603,371,-367,-82,193,584,-33,33,
    9,-285,202,-164,-9,96,285,72,130,483,-149,96,251,251,86,-101,
    -710,-763,-1309,-1096,-304,251,545,347,531,473,405,-19,82,-289,227,908,
    1207,1178,86,-816,-714,-1106,-1270,-265,188,512,299,173,-169,-570,-545,-555,
    251,492,492,637,289,106,-478,-797,-690,24,434,125,-207,-57,-777,-1072,
    -599,149,357,86,183,-91,-666,-183,-169,173,743,241,-748,-1149,-922,-816,
    -241,43,-241,-507,-647,-647,-246,-173,-38,231,-898,-821,-579,-1502,-705,-67,
    400,367,-227,-729,-811,333,507,840,835,763,951,183,-391,-637,-859,-980,
    188,676,995,473,753,62,193,613,1111,637,1101,1405,1173,1043,526,570,
    473,217,695,347,415,768,-309,492,811,787,231,198,352,318,724,884,
    975,898,-67,-227,-1608,-1806,-1289,-840,-347,-782,-468,144,-536,-289,-536,-657,
    -342,-449,236,178,188,-628,-782,-1048,-28,-487,-96,425,-454,473,217,1125,
    1024,932,57,43,-4,-574,-328,-135,772,618,391,280,14,-1565,-492,-183,
    -550,-140,130,1285,468,-323,-661,-1521,-1376,-154,275,768,903,-309,-400,-753,
    -908,-1352,-1845,-888,-169,-357,-560,-309,-425,-19,-386,-473,632,1260,516,1014,
    772,1270,1111,439,376,294,241,-541,-608,-135,227,714,835,376,1178,864,
    164,53,231,391,-48,371,584,1169,666,463,478,309,347,280,734,483,
    541,-173,48,-777,-86,-236,-753,-33,492,700,323,381,294,371,328,903,
    328,144,628,294,67,-294,-454,-473,-260,-628,-53,-120,-227,318,-140,666,
    497,270,-560,-62,-603,-840,-33,-207,946,251,-260,-695,-1164,-1207,-1144,-594,
    -178,-816,-603,-140,-545,-314,-246,-410,-444,14,396,768,111,574,367,-821,
    -1111,-1115,-1328,-1202,-521,-599,-183,-67,-164,130,1028,666,299,1270,1652,990,
    951,1280,347,-594,-82,-531,-797,-487,-468,-231,-710,-347,-246,82,-82,-526,
    -9,53,183,86,-391,-816,-1149,-1217,-1159,-850,-628,-787,-260,-560,-845,-289,
    -260,-357,130,260,550,874,1101,1251,932,1333,961,1057,685,526,1014,1198,
    1014,526,623,207,-33,72,-318,-555,-19,-159,-19,-67,-217,-19,115,304,
    -314,-681,-410,-1130,-990,-724,-961,-855,-396,-115,-801,-1144,-893,-507,-391,-111,
    -632,-763,-371,212,86,217,260,0,478,492,521,671,550,913,1019,512,
    545,608,53,599,623,352,362,-202,-434,-222,-217,-497,-265,-28,212,574,
    -91,-82,-72,-275,-188,-396,-434,-246,-193,-487,86,362,125,-140,-53,-154,
    -685,-1000,-458,-173,-82,-125,-285,-217,169,560,550,400,545,642,338,294,
    666,608,507,859,975,768,429,48,328,-120,106,386,-120,106,48,-473,
    -217,-342,227,275,48,53,-468,4,-28,-222,72,202,-111,-57,169,48,
    0,270,115,217,-241,-236,-782,-1057,-661,-1077,-864,-613,-439,-275,4,144,
    -115,371,154,-130,-28,91,294,-101,-115,43,144,294,-333,-198,-222,-497,
    -275,-299,-299,-159,458,400,671,922,623,125,-96,-120,-111,-4,-77,19,
    236,72,38,-101,-536,-342,-908,-1086,-917,-700,-608,-555,-357,4,-28,-816,
    -700,-507,33,342,386,391,777,657,589,396,-82,-333,-352,333,855,821,
    608,1004,1120,512,444,212,53,420,77,202,-33,-768,-280,-309,-782,-729,
    -478,-188,-410,-483,-28,-82,-386,-657,-473,-101,38,-299,-405,-101,-130,-154,
    -135,-516,-458,173,28,328,352,323,96,106,120,309,579,415,594,637,
    531,309,338,710,806,531,48,0,-28,-371,-483,-565,-642,-468,-487,-821,
    -864,-198,111,-304,-33,-77,202,285,-318,-318,251,314,-246,4,299,352,
    120,347,922,719,67,-164,429,217,425,550,202,178,212,386,-62,38,
    289,637,497,333,666,265,623,381,246,222,-173,-632,-850,-323,-560,-874,
    -719,-541,-251,86,53,24,-86,318,758,1202,1241,864,850,526,183,169,
    77,299,-212,-362,-497,-869,-647,-666,130,-222,-333,19,-386,-289,-676,-695,
    -246,-681,-695,-748,-661,-516,-314,-280,-217,14,241,106,-357,28,376,304,
    342,1014,647,318,169,-135,-207,-67,-260,-550,-420,-497,-86,342,420,734,
    236,-86,-294,-309,149,120,144,77,-72,-135,-173,-386,-241,-77,-396,173,
    207,478,719,318,545,-101,-207,4,144,473,589,734,685,396,357,57,
    -236,-140,164,280,352,-140,-700,-478,-763,-1193,-1096,-826,-647,-101,159,574,
    826,342,125,-91,86,-19,-33,338,637,415,323,657,888,541,661,599,
    371,444,748,545,555,772,516,188,-164,28,-9,685,265,-304,-294,236,
    -33,-599,-193,-111,-198,-584,-806,-729,-787,-1130,-1265,-1227,-879,-415,-48,318,
    338,531,299,-14,-439,-207,-294,-521,-231,188,492,236,545,545,-9,212,
    130,-62,681,251,-28,-33,-164,-72,-48,-82,188,111,362,439,106,309,
    -135,-125,38,91,-125,270,536,4,-77,-265,-338,-743,-574,-333,-294,-599,
    -323,-386,-454,-77,-231,-270,-478,-516,-106,-19,202,4,86,449,314,19,
    164,-82,-260,-212,-449,-14,-309,-82,280,381,144,173,-212,-487,-429,-347,
    -318,178,347,270,840,671,613,599,188,371,9,159,463,289,265,246,
    676,207,115,439,24,-82,164,28,-463,-342,-96,-304,-565,-212,-420,-1125,
    -710,-1038,-1227,-690,-420,-222,207,-43,72,-28,-415,4,-400,-352,-169,101,
    729,400,763,1362,830,594,1067,323,-188,415,-62,-299,323,700,125,169,
    125,487,710,4,82,53,734,400,154,251,352,454,376,-318,-531,-347,
    -657,-690,-980,-521,0,-251,-710,38,285,86,497,-28,169,618,28,352,
    -43,125,405,338,111,265,637,280,-125,-357,-516,-367,-314,-101,62,275,
    260,-265,0,-77,-198,-483,-371,-908,-705,-120,-115,96,28,381,763,386,
    294,120,-454,77,241,-507,-357,-111,-787,-685,-77,-198,-256,-14,608,371,
    444,913,33,-270,-96,260,338,425,289,-86,-299,-864,-806,-376,-149,62,
    352,458,91,-43,289,91,33,560,82,130,111,154,222,347,72,-193,
    642,-173,-265,-386,-33,-28,-560,-260,-391,-429,-91,-251,-618,-768,-603,-352,
    -434,53,33,-270,-357,-289,-217,-67,-62,-376,-135,618,782,463,188,681,
    618,594,942,1115,1483,859,608,410,512,294,-212,-333,-227,333,-193,-415,
    -405,-714,-642,-628,-739,-574,-304,-38,-173,-729,-864,-1014,-1082,-937,-985,-1198,
    -946,-830,-521,-57,-434,-202,352,628,864,768,536,458,594,685,62,371,
    531,560,801,410,618,618,260,-357,130,280,-328,347,72,-531,-19,299,
    9,-4,154,376,-4,-468,-9,-159,-48,-159,-154,-676,-1236,-531,-381,-676,
    -512,-9,376,681,695,19,-280,-159,251,565,4,-623,-623,-623,-584,-468,
    -217,-9,-43,227,-169,-144,48,48,280,62,173,106,48,144,275,463,
    38,-135,-386,-425,-43,-241,-67,420,125,144,135,-86,9,9,251,386,
    599,821,623,454,183,-198,-405,-570,-434,-53,294,338,111,632,198,-38,
    111,-246,-217,-328,-444,-164,202,275,169,101,294,579,294,120,541,0,
    -270,-4,28,-198,-367,-38,497,434,367,734,371,449,53,-599,-797,-1159,
    -1285,-1299,-1294,-1004,-318,-231,-222,33,299,285,265,173,135,-24,0,19,
    -57,227,314,309,299,198,164,275,376,753,1096,1241,1579,1251,1033,1289,
    792,106,77,-304,-545,-512,101,507,48,188,164,-729,-681,-251,-106,285,
    299,217,-342,-628,-937,-1256,-1415,-1173,-1009,-903,-657,-685,-541,-159,0,-48,
    183,1130,1454,1256,961,966,739,574,309,-318,-260,-246,-169,106,338,821,
    1062,642,917,951,497,96,38,-391,-193,434,227,507,463,106,-603,-932,
    -613,-690,-584,-420,-420,-260,-159,-328,-231,-410,-241,-178,-333,-241,-415,67,
    -144,-748,-512,-608,-429,-106,38,256,289,-77,-333,-526,-874,-971,-1289,-1260,
    -782,-922,-1106,-1115,-120,38,304,966,1507,1855,1415,1246,1091,1396,623,101,
    198,-53,-434,-637,-106,318,483,714,507,661,811,797,4,-236,323,101,
    -270,-507,-570,-661,-990,-801,-758,-632,-454,-144,-19,449,763,-24,67,429,
    236,125,149,135,574,178,473,328,-77,-53,-280,-231,-9,526,816,1053,
    772,589,376,-120,-14,193,-314,67,478,77,-294,-101,-758,-676,-347,-376,
    333,-260,565,637,217,260,82,135,386,599,594,425,309,169,-231,-371,
    -246,-550,-1449,-1057,-700,-188,-135,125,420,-159,-82,48,-62,-367,-381,-362,
    -700,-1067,-1067,-1246,-1178,-1082,-574,299,425,468,685,628,106,-140,-381,-115,
    62,270,251,613,1028,724,560,541,338,-38,-120,309,391,338,589,603,
    487,256,256,-120,-202,-217,-526,115,-38,-367,-86,-115,444,371,140,-178,
    -492,-536,-391,-328,-314,-526,-536,-149,178,-14,-48,57,48,294,275,246,
    714,492,-154,285,154,173,38,-304,-149,-67,-169,-101,-57,463,1144,478,
    178,-246,-942,-1048,-985,-661,-77,444,724,768,922,1178,458,642,898,449,
    357,-48,260,227,-275,-768,-1328,-685,-555,-473,-212,-111,-536,-1000,-951,-1516,
    -1275,-270,371,1082,1483,714,241,-415,-1125,-937,-1038,-1048,-840,-347,-285,-579,
    -381,57,768,816,260,589,415,314,376,33,792,405,120,309,231,579,
    43,48,53,91,449,599,555,400,149,-183,-458,-473,-173,-425,-458,-584,
    -478,-101,333,-415,-434,-516,-729,-555,-188,265,57,526,106,212,-67,-333,
    -57,314,251,541,-4,-705,-38,-304,-164,125,367,685,434,420,386,-367,
    -236,-685,-811,-516,-125,637,367,246,917,1159,96,-608,-381,-149,-231,-531,
    -82,-202,-681,-154,512,-657,-434,-62,82,550,173,526,236,666,347,512,
    613,-367,299,-212,-855,-555,-1019,-893,-516,-594,-613,-111,-1057,-666,-743,-942,
    -236,589,763,111,700,265,-719,-792,164,217,777,1415,342,-43,-507,-1251,
    -1048,-536,-9,492,1091,299,434,473,270,72,-159,115,-82,681,270,734,
    497,497,140,-309,-212,-806,-415,-531,86,159,149,357,352,328,275,294,
    -106,-884,-1550,-1478,-1091,-463,-222,362,777,1434,1628,1400,439,241,352,-265,
    212,183,144,260,642,285,666,415,338,922,183,352,169,125,-246,-801,
    -270,-628,-328,-550,-632,-966,-425,-222,-62,130,-9,845,24,-256,-130,-338,
    -33,444,48,72,705,512,483,1260,1159,579,855,347,-106,-357,-898,-449,
    -570,-589,53,309,231,405,710,584,743,1120,618,-376,-67,-222,-492,-357,
    -782,-246,-512,-106,222,299,-512,-632,-420,-608,-444,-574,-285,198,381,734,
    507,449,-82,-342,-275,-135,342,381,589,657,864,342,487,-101,-227,-410,
    -917,-971,-265,265,676,613,666,816,855,608,-159,212,449,38,-120,222,
    24,352,-9,-565,-53,-280,120,-251,-270,67,260,314,96,144,19,125,
    391,574,859,376,101,-256,-410,-676,-1275,-1193,-1241,-840,-879,-299,-512,-241,
    -91,-400,-246,-9,-4,-396,-130,787,1188,1251,1386,1120,1381,864,429,251,
    -111,77,-130,-777,-1057,-1125,-995,-932,-676,57,-33,-289,536,342,309,367,
    -468,-367,-724,-507,-690,-729,-632,-415,309,-323,-657,154,294,53,314,362,
    183,289,439,555,289,86,-260,-724,-555,-106,-106,178,96,-48,222,304,
    193,-67,72,-178,-396,-96,-241,-217,-478,-574,-4,-188,188,429,555,1038,
    946,685,734,193,-400,-835,-855,-512,-193,-159,-183,120,328,439,125,-198,
    347,396,632,111,236,541,-82,-772,-594,-323,-328,-458,-1009,-801,-420,-362,
    -429,-545,-971,-1043,-985,-434,86,294,628,729,1140,1173,512,275,-96,-193,
    -207,-294,-497,-236,-14,173,96,502,922,724,690,410,241,367,48,-444,
    -560,-338,-454,-613,-608,-439,-222,-574,-801,-574,-193,-198,-342,-400,-526,-115,
    -125,-222,-801,-719,-386,-405,77,14,391,91,260,347,135,33,-502,-62,
    -62,-483,-584,-816,-570,28,-256,43,449,164,512,473,507,304,289,280,
    318,705,729,647,-43,-159,77,-188,-140,-797,-898,-318,-188,82,323,342,
    497,1236,884,734,111,-169,352,202,367,-314,-309,-521,-251,53,212,260,
    33,241,149,391,342,483,72,-207,545,202,135,28,-241,-202,-43,183,
    -72,280,468,961,1004,913,1173,1101,922,410,135,106,101,0,0,280,
    260,376,106,-246,-183,-173,-53,-434,-637,-864,-285,-24,-125,299,241,391,
    -173,-57,-33,-483,-690,-536,-381,-584,-444,-574,-748,-545,-405,-231,323,676,
    560,652,415,-57,-415,-425,-338,-410,-357,115,516,545,1033,869,637,642,
    -24,256,-33,-338,-212,-1043,-980,-1086,-985,-1304,-1217,-1014,-710,-285,-260,33,
    38,4,-19,-144,-333,62,-82,159,352,434,946,840,381,86,140,-140,
    -763,-676,-270,77,299,-96,-125,328,729,294,0,140,154,386,816,584,
    400,207,-86,130,-357,24,135,-710,-671,-154,-599,48,275,-516,231,-4,
    -338,-62,91,589,700,381,628,420,-111,130,294,-19,-14,-198,-96,246,
    0,-144,-111,227,1014,1009,642,753,217,415,884,367,352,246,-367,-352,
    -323,-487,-154,-347,-521,246,-173,-381,-48,101,115,202,603,560,512,115,
    -299,-695,-555,-415,-821,-1019,-676,-671,-661,-768,-830,-632,-362,-396,-425,178,
    140,-19,14,183,299,400,299,-24,-140,-468,-376,-497,-864,-9,140,-140,
    28,96,256,323,599,811,628,487,111,115,231,608,48,-222,115,164,
    91,-101,705,613,222,275,0,-275,-690,-623,-835,-782,173,9,130,135,
    19,140,-140,57,270,265,574,367,62,-38,-449,-579,-285,-48,-106,-193,
    178,647,724,826,270,159,72,-227,-217,-246,-338,-410,241,67,-217,314,
    502,425,183,251,19,-434,-188,-111,144,222,-96,144,-96,-48,-183,-396,
    -396,-338,48,-256,-251,173,154,-106,91,106,-38,-502,-62,86,120,333,
    -130,-125,241,483,86,-72,115,357,531,352,251,217,-19,-256,-106,53,
    91,0,227,497,806,1053,787,318,198,-217,-661,-768,-468,33,-246,-507,
    -492,-603,-932,-763,-1000,-888,-420,-82,33,487,637,391,347,-236,-434,-521,
    -555,-898,-792,-299,-444,227,265,72,367,106,251,72,-246,-227,-144,-24,
    -38,0,-67,-57,-183,67,24,19,241,352,753,951,942,1024,1038,497,
    429,376,-24,-120,-154,-222,43,173,48,198,14,-173,-53,-101,43,275,
    458,439,140,613,816,594,710,719,449,-4,-270,-362,-371,-574,-666,-473,
    -806,-748,-391,-937,-782,173,125,-91,367,497,521,492,241,-4,106,159,
    -111,19,434,164,53,-62,-178,-183,198,77,135,454,449,642,458,265,
    299,-48,-294,-410,-376,-318,-516,-550,-487,-584,-661,-710,-743,-371,-294,-386,
    -241,-19,-106,24,227,357,169,-19,-178,-101,-212,-439,-439,-396,-202,-33,
    -144,-700,-874,-637,-700,-565,-434,-183,193,241,396,821,710,386,198,188,
    -96,-96,48,0,473,734,555,772,729,739,753,657,748,347,434,570,
    487,415,222,135,173,362,342,-62,140,275,333,768,690,565,265,77,
    125,367,439,256,120,-265,-560,-541,-304,-309,-202,-38,77,193,28,-19,
    19,-338,-173,-19,-183,-140,-256,-285,-178,429,352,96,251,-149,-77,-130,
    -492,-357,-217,-623,-560,-454,-371,-227,53,-429,-497,-125,-275,-371,-347,-275,
    -314,-352,-444,-289,-285,-642,-850,-937,-995,-584,-314,-289,251,125,-130,-241,
    -304,-434,-734,-536,-342,-111,-289,-396,-285,-246,-115,-169,-9,304,82,125,
    -77,-57,115,251,285,82,91,376,241,265,115,265,265,144,-425,-468,
    -135,-371,-545,-589,-599,-362,-169,-222,-33,449,710,570,391,241,748,603,
    483,603,763,589,357,299,371,265,-24,57,33,-67,101,9,241,120,
    -24,202,130,-86,144,48,241,473,405,478,236,429,386,386,270,154,
    405,512,19,-86,265,159,-67,-159,-193,-222,-376,-410,-458,-338,-77,-381,
    -594,-623,-574,-352,-420,-550,-154,-82,-323,-251,-256,111,164,-111,135,207,
    449,289,217,342,454,246,67,217,62,149,33,-236,-188,-299,-497,-410,
    -106,285,183,101,227,140,-246,-381,-584,-405,-48,-62,-101,82,77,28,
    24,19,338,367,125,265,43,183,429,217,285,188,405,376,72,-125,
    4,-164,-352,-72,-188,67,207,-28,289,212,43,0,-106,33,-53,-371,
    -260,-449,-251,-314,-483,-169,-280,67,-19,77,483,318,115,120,164,391,
    236,304,241,458,483,280,487,468,652,420,429,367,516,507,275,285,
    -33,86,188,231,86,-188,24,-111,38,-43,-130,-415,-545,-444,-531,-685,
    -1053,-850,-647,-816,-512,-434,-478,-144,-338,-188,111,260,270,285,96,130,
    -222,-169,-120,-415,-541,-318,-376,-309,159,-91,53,-14,251,265,-314,-280,
    91,-28,-135,140,202,260,425,77,-67,-43,-154,-241,-333,-265,-173,314,
    367,33,159,362,101,43,328,289,101,227,449,975,555,77,154,-24,
    -115,-270,-449,-473,-91,53,-96,-280,-169,-169,-57,-333,-115,-101,-251,33,
    28,642,671,681,236,130,256,246,202,-120,362,613,772,806,652,149,
    38,-169,-251,43,-135,-362,-309,198,449,231,275,492,212,-19,120,0,
    236,352,222,28,-193,-405,-516,-661,-565,-231,4,-212,-420,-154,-43,140,
    -251,-53,-38,67,328,115,333,207,-188,-38,260,-91,-304,-318,202,-173,
    -613,-420,-642,-483,-516,-594,-724,-1130,-980,-507,-632,-652,-333,4,217,212,
    -72,222,-57,-140,144,125,173,231,169,502,579,289,24,-251,-458,-444,
    -183,-415,-816,-700,-338,-314,-376,-347,-207,-589,-246,-91,-154,-275,-478,-164,
    106,101,-62,111,193,24,434,429,371,367,140,347,560,705,956,1115,
    1144,971,1004,835,763,845,531,91,-149,-256,-241,-362,-681,-512,-507,-429,
    -338,-628,-260,53,231,111,62,256,227,487,516,724,748,574,285,241,
    207,53,-57,-9,285,589,599,396,265,193,53,-371,-381,-338,-473,-198,
    -260,4,53,-149,-130,-33,4,-62,275,265,425,400,86,-96,-454,-362,
    -439,-874,-690,-526,-516,-183,-144,-33,101,260,217,173,280,328,371,173,
    333,391,169,-86,-82,19,-57,-415,-333,-463,-888,-671,-830,-816,-840,-632,
    -758,-642,-304,-410,-449,-574,-236,-154,9,-9,-314,-43,-106,-497,-140,-415,
    -24,275,-135,323,497,371,212,-72,144,391,386,400,589,231,183,463,
    362,429,-67,-415,-371,-193,57,53,212,299,323,183,4,-173,-144,-62,
    -410,-376,-154,-48,57,246,526,652,507,589,589,386,260,270,-4,-62,
    154,4,-212,-198,-647,-671,-429,-710,-584,-391,-304,-188,-217,135,-43,-483,
    -299,-342,-487,-444,-256,101,231,106,352,198,101,115,-38,-246,-342,-260,
    -589,-338,-280,-294,-4,-207,130,57,362,362,275,599,410,314,227,-33,
    -57,-207,-164,-304,-386,236,135,589,164,236,96,-338,-120,-850,-574,-594,
    -415,-144,236,888,222,652,570,647,975,487,705,420,376,473,207,396,
    -149,-9,-338,-676,-53,-347,-309,-666,-77,357,149,265,86,212,420,454,
    594,975,859,946,1120,724,1053,845,681,671,565,772,458,415,492,357,
    309,-53,111,-33,-227,-294,-396,193,62,-178,169,299,270,-28,19,270,
    57,299,256,159,144,144,-149,-381,-4,-207,-449,-444,-541,-371,-217,-405,
    -439,-198,-111,-251,-603,-521,-178,-115,-299,270,657,207,-125,-420,-342,-207,
    -512,-724,-657,-140,-318,-565,-487,-231,-227,-207,-260,-603,-270,-270,-391,-328,
    -217,357,222,-48,-251,-115,270,-212,-77,159,-38,125,-57,-357,-222,-603,
    -768,-502,-603,-376,-62,-613,246,328,381,473,4,217,14,-135,333,299,
    362,357,62,797,458,-43,-101,-415,-48,-154,-400,-101,-72,101,-53,14,
    -135,9,-96,-207,362,299,9,-77,115,-4,-53,14,-415,-405,43,-9,
    43,207,444,782,599,458,159,-72,0,101,53,28,198,212,120,454,
    531,449,362,367,154,48,347,212,-169,-342,-468,-647,-821,-753,-352,-555,
    -632,-323,-555,-106,72,-164,120,-77,202,82,-275,-82,-53,-323,-415,53,
    135,-231,-241,-400,-212,-48,91,188,347,492,454,202,125,111,-265,-193,
    -536,-531,-396,-681,-599,-299,-314,-526,-314,-120,-77,-613,-652,-425,-270,-188,
    -570,-371,-159,-285,-318,-256,82,-28,4,-72,-43,376,463,410,202,347,
    299,256,212,135,183,376,492,584,579,632,193,207,246,67,-198,24,
    212,275,371,140,217,492,188,96,492,555,386,-246,-246,-164,-231,-120,
    -478,-777,-710,-666,-632,-391,381,734,768,739,454,367,410,144,-33,62,
    420,661,584,647,531,241,275,111,217,72,265,-53,-241,-38,-135,-4,
    -299,-410,-347,-603,-821,-628,-420,-169,231,144,135,135,-217,-304,-314,-241,
    -420,-396,-212,-9,222,294,53,251,483,396,120,241,178,-169,-454,-362,
    -227,-391,-613,-579,-236,-9,396,458,53,33,101,33,-425,-425,-594,-352,
    149,-115,-86,4,-67,-294,-48,193,289,714,724,338,9,-48,236,594,
    826,734,386,275,-333,-579,-908,-1004,43,101,202,333,458,444,265,236,
    371,400,314,386,589,1019,1260,1120,961,333,144,183,-159,-294,115,169,
    550,342,0,-188,-468,-96,-82,-57,115,-294,-231,222,251,91,77,-4,
    -72,-149,-444,-198,-285,-173,-96,222,120,101,86,-130,111,-101,-173,-371,
    -526,-420,-323,-444,-797,-826,-265,-82,-188,115,212,256,318,357,734,589,
    251,-48,-154,-454,-618,-782,-338,-14,-246,-38,-188,-367,-434,-260,-560,-362,
    19,-43,-28,516,-86,-256,-82,-367,-217,91,-154,-724,-4,-9,-222,57,
    -125,-352,-115,-246,-695,-183,342,782,734,695,318,425,376,-207,77,241,
    43,82,231,-57,-371,-202,-222,-309,-294,-96,-589,-294,33,-149,241,-159,
    -115,410,526,608,502,280,289,-193,594,743,468,183,391,323,473,14,
    -589,-198,-24,637,154,246,391,473,695,-57,-256,289,-251,-608,-560,-777,
    -38,154,-101,-371,-120,106,217,-314,-86,280,-342,222,43,487,62,376,
    642,28,-53,-579,-695,-1004,-855,-589,-1120,-1410,-1270,-1560,-1333,-1130,-454,-231,
    -420,-676,-439,251,-111,-400,-285,241,-202,468,690,-396,381,555,429,62,
    347,135,-454,-193,9,-14,140,-28,-458,77,178,-212,-256,-14,-33,328,
    739,376,-96,362,-111,-14,487,-33,4,-130,328,149,-28,111,-67,-154,
    178,280,33,82,294,222,178,188,9,594,347,222,545,724,391,135,
    739,101,-183,-246,-164,-314,-236,57,-314,-91,-231,91,410,212,333,516,
    724,1033,787,-14,396,521,-14,-33,-304,-275,101,463,328,-149,-309,-82,
    91,-154,-695,-429,-270,-53,130,169,-19,-28,275,207,-24,82,77,-91,
    -420,-28,-24,236,-169,-574,-198,-371,-236,-483,-458,-425,-154,-217,-217,-285,
    -19,285,149,72,101,120,386,396,169,236,444,405,91,289,164,-439,
    72,207,-125,-183,-285,-130,-231,14,-77,82,135,-101,-106,-96,-106,-178,
    202,-415,-381,9,106,43,-492,-362,-497,-256,342,106,-231,-212,-135,386,
    251,9,-82,4,154,381,125,231,231,-53,101,-323,-82,-82,371,217,
    -289,53,-101,38,367,4,-178,-468,-536,-130,154,193,304,227,497,280,
    342,183,-314,420,265,-202,-270,-429,-227,-439,-342,-198,-178,-169,-86,-309,
    -367,135,429,101,-299,217,309,38,188,376,178,24,376,173,159,251,
    82,642,487,193,-33,231,371,434,222,-323,96,565,391,62,-4,251,
    584,280,9,-19,53,19,256,28,-342,-570,-676,-323,-458,-140,-333,-101,
    357,19,-43,342,193,536,579,338,444,420,289,212,-202,-439,-700,-874,
    -1082,-1028,-1028,-956,-714,-758,-231,299,850,429,265,463,637,425,314,280,
    -96,111,338,391,-19,-241,-347,-198,386,323,120,289,280,690,826,502,
    -57,57,458,386,415,154,38,-33,-62,-125,202,164,236,251,159,-198,
    -357,-72,-101,-594,-304,62,-169,-101,-53,-101,77,82,28,86,487,188,
    -115,164,-154,-241,-265,-574,-700,-637,-483,-357,-396,-67,-24,77,-135,77,
    19,-24,101,57,188,19,275,-53,-43,-28,-101,-280,-294,-304,-270,198,
    19,-202,256,202,541,632,347,207,-323,-420,-729,-521,-719,-623,-719,-439,
    -338,-487,-318,-227,67,-222,-125,-589,-222,106,-57,763,381,198,376,4,
    -28,-164,-169,-304,-285,-425,86,-178,-231,579,289,111,-159,19,-67,-149,
    -429,-140,62,-391,-381,-236,-405,-347,173,618,681,512,357,420,357,169,
    458,-91,173,-323,-657,-227,-82,173,188,550,874,1318,995,1072,1285,884,
    782,458,840,434,14,-19,-415,-371,-405,120,391,705,811,826,690,623,
    637,570,-82,-400,-352,-681,-478,-381,-309,-628,-246,-144,-338,-342,-512,-328,
    -183,-48,140,222,-270,-48,86,-483,-521,-125,-545,-381,-454,-120,275,246,
    -28,-140,-144,-318,-227,-19,241,256,647,908,690,512,681,603,198,212,
    -164,-144,371,342,222,-43,-628,-415,101,207,371,280,594,154,-106,-120,
    -521,-666,-198,-371,82,-241,-86,-72,-391,-410,-908,-550,-333,-294,-96,-120,
    -67,-434,-700,-400,-362,-140,0,-618,-652,-294,-420,-188,-333,-314,-323,-38,
    -48,-386,-4,120,164,623,376,294,342,28,270,676,666,526,376,647,
    410,-183,-91,458,-111,-632,-458,-777,-710,-864,72,429,33,236,-164,-53,
    -178,33,28,-96,57,130,135,-371,-231,-400,-400,-159,0,323,48,159,
    -62,-458,-487,-579,-821,-531,-91,33,724,806,657,328,-14,-91,-487,-183,
    -154,-140,434,222,352,-72,-19,67,-473,-212,-67,487,951,768,246,323,
    -140,-154,241,-38,188,265,-101,-396,-594,-652,-429,-164,130,323,410,-57,
    -193,-410,96,77,-72,-183,-589,-410,-169,-159,-449,-231,-608,-700,-289,48,
    130,270,111,309,352,-188,-342,77,164,275,-260,-975,-468,-241,159,-304,
    -96,24,-666,-652,-1135,-792,-425,24,502,1053,1048,748,265,-734,-855,-444,
    4,202,1038,884,1120,429,-748,-739,-1009,-425,792,1439,1057,1198,265,101,
    681,1009,1362,1149,478,-772,-743,-159,-236,299,338,-193,227,961,608,82,
    -536,-318,1710,1603,734,-516,-2096,-1309,28,946,1140,1106,-183,-1033,449,-512,
    512,-526,173,2217,1338,1246,-608,1057,951,1111,550,-526,164,-347,850,289,
    806,9,67,-811,-1951,-908,-628,2086,599,-753,-1541,-1521,-652,-502,-536,-589,
    251,705,2135,1028,966,724,1004,1458,-830,-231,-768,545,280,-908,-111,-1748,
    -1299,-1425,-1724,-1850,-570,-463,-396,734,1082,1961,758,-661,-705,-758,342,366,
    246,-559,-666,-974,342,-130,-1066,-617,-1712,-77,-33,1132,1860,1812,1807,1190,
    693,346,-240,-568,-2277,-1651,-81,457,774,-163,-153,274,538,447,173,548,
    1971,1600,1134,740,134,-946,-1666,-1335,-1680,-1781,-2170,-1089,-201,854,1060,-278,
    -235,38,661,1386,2258,1404,441,-719,-383,-115,-627,503,-105,-19,-847,-617,
    541,-81,-507,-440,28,248,-143,430,1095,803,205,-95,-176,-707,-1166,-324,
    348,821,1117,998,625,-544,-119,-28,162,-329,-1068,-1254,-772,-138,-281,-1583,
    -2054,-1840,-128,428,157,566,-633,433,157,9,909,228,114,-114,-908,-1156,
    -961,-727,-737,-1055,-1031,-679,-846,684,204,508,1135,-47,798,-489,427,318,
    484,327,-840,-716,360,977,317,388,37,-23,-85,-426,-1118,-564,-56,341,
    478,260,-161,0,118,-468,-525,-515,302,222,331,1542,841,1092,420,-283,
    -463,297,311,897,1370,174,340,-340,-1242,-1326,-1015,0,490,217,-721,-651,
    -669,-509,509,358,23,231,669,207,-268,-61,-268,-489,-254,-211,-546,-776,
    -494,381,1025,955,569,-324,112,1044,1288,404,-150,-940,-794,-469,-695,-610,
    -746,-479,582,164,586,51,-229,502,-239,-248,-187,9,286,-881,-979,-412,
    -548,-389,-862,-585,702,768,473,-60,-519,-440,-641,1137,1460,627,538,-238,
    -813,-247,-617,-645,229,860,261,210,1555,822,-616,-808,-350,-228,28,1582,
    1498,886,713,-167,-550,-914,116,433,680,125,-680,13,-647,-1178,-1090,-195,
    -37,656,1042,986,688,-363,-674,-148,493,660,553,967,688,353,-134,-692,
    -1120,-785,78,915,859,784,664,436,478,-482,213,292,-371,-547,1159,820,
    -245,-459,-769,-848,-658,-4,616,1125,245,481,537,9,97,712,1138,527,
    208,309,296,-596,-716,-832,-1336,-633,-471,78,462,-64,129,-207,-831,-401,
    235,1089,1467,516,226,87,-452,-682,-696,-225,488,184,244,-92,-244,-340,
    -32,442,506,483,1349,1399,736,520,-400,-556,-989,-1044,-1030,-597,-234,505,
    -331,-951,-275,-689,-652,-464,-137,215,-55,137,725,-68,-1170,-587,-178,-59,
    -55,371,114,-165,-197,-261,-284,-394,-242,-513,4,155,-613,-915,-824,-700,
    -453,77,576,224,-219,-201,22,663,745,-105,178,868,557,310,-379,-260,
    -511,-634,-255,-424,-273,-214,-50,693,406,-95,31,127,-469,123,752,305,
    132,-227,54,-118,104,163,-154,-755,-18,974,632,523,323,-213,527,-22,
    -236,-231,-172,386,745,890,608,858,844,762,885,703,45,-186,490,494,
    -412,-535,-571,-267,131,-843,-915,-797,-444,267,403,95,-40,212,461,489,
    86,-199,-606,-158,-656,-972,-1293,-719,-823,-415,-58,-492,-153,45,-94,474,
    451,153,1205,1602,1056,-243,-636,-1083,-284,-148,-275,-631,-117,252,-559,-676,
    -297,860,1117,743,779,1441,1004,670,679,472,234,-211,22,44,-355,-215,
    -301,-22,233,350,471,530,579,512,1060,646,-130,-170,475,623,794,610,
    103,318,161,497,125,-210,-860,-147,658,770,300,-380,-22,-156,-107,-407,
    -134,590,147,-183,-58,-496,-107,661,720,415,464,353,576,947,589,183,
    -35,276,477,696,-129,-763,-772,-575,-580,-687,227,454,405,793,258,-187,
    236,-218,-401,-347,-396,-115,-195,8,-365,-876,-587,-805,-498,-444,48,164,
    222,-582,-715,-488,-1053,-1239,-1159,-1275,-1514,-164,821,297,-528,-901,-927,-514,
    -35,279,669,709,323,-416,-549,-372,-957,-828,-872,-465,-31,110,788,199,
    -88,-349,-672,-132,-451,-199,654,835,-269,296,826,35,-852,-1011,-446,26,
    485,216,105,401,-114,-878,-269,110,-30,4,167,-745,-546,-850,-991,-683,
    -101,467,462,885,418,-229,656,801,-127,123,528,770,343,246,-241,-518,
    -457,-316,-584,588,483,632,1498,1155,153,360,829,-799,21,596,-640,-206,
    -302,-657,-868,-442,-368,-385,8,262,-889,-1007,-30,-766,43,-109,35,-249,
    -424,-192,-805,-577,-599,-769,-437,-769,-205,467,603,-113,-563,-397,-768,-676,
    -650,-668,100,405,-165,-759,-418,26,239,-135,-540,-758,-806,-383,17,562,
    418,-21,-609,-217,-156,156,600,509,165,30,117,91,447,443,408,-812,
    -1147,-278,-712,212,469,-91,881,82,-620,-329,-390,-407,850,1318,550,17,
    -229,138,320,286,411,160,255,-212,-142,476,766,922,774,735,549,618,
    506,393,363,263,523,644,-138,224,885,942,99,82,552,479,315,418,
    392,643,1229,1605,858,1022,668,426,-181,-250,357,913,672,38,198,340,
    770,-654,-391,-219,662,1273,938,387,318,-253,73,94,-1027,25,60,300,
    -8,-90,154,798,897,274,107,-725,-1008,-330,231,-471,-943,-557,-664,-951,
    -625,-450,-758,-355,17,-59,256,55,115,569,697,479,295,162,-68,384,
    0,17,303,-94,-106,-68,-311,-1239,-491,-687,-815,-862,-508,354,-29,-25,
    -678,-584,38,55,383,315,-724,-404,473,319,613,1128,-523,-604,-17,-634,
    -80,-408,-29,651,663,-4,-973,-1348,-1560,-999,-178,72,344,135,581,373,
    416,-220,-135,-76,-33,373,-398,-449,-899,-670,-703,-368,-152,-72,-38,533,
    410,-207,-93,520,122,-42,-309,-292,118,799,452,-186,-186,-786,-735,190,
    262,557,1140,878,751,92,-388,-654,71,434,160,-67,-80,-455,-873,-594,
    -995,-602,564,354,471,320,311,214,223,362,311,454,471,366,-164,-54,
    -412,-963,-386,-386,-1143,-916,-155,-243,-441,-403,-873,-440,-12,251,8,16,
    96,-952,-381,-167,-377,-406,-352,-238,104,632,-192,-159,406,686,-46,-506,
    485,368,661,318,-368,271,769,-351,-133,614,112,789,1157,87,367,885,
    125,354,889,776,-83,95,596,16,742,1126,458,416,550,404,-245,-541,
    -483,8,195,-162,-303,-312,-233,-237,12,66,12,108,-74,-528,-569,245,
    544,906,764,552,66,-635,-332,-149,377,149,-344,-356,-78,576,464,290,
    149,-49,-472,410,439,240,240,45,534,49,95,-99,-136,-641,-550,368,
    335,186,12,318,-202,-400,-991,-1157,-739,-318,586,586,540,-37,-825,-1056,
    -515,-565,-313,577,-24,-338,49,-300,-304,-226,-634,-115,263,-172,-321,-695,
    -292,325,131,-218,74,49,366,102,-209,180,-250,-230,65,365,127,554,
    -160,-307,-221,-467,-385,-861,-303,-463,-180,82,545,787,237,155,-454,-831,
    -73,-122,122,311,-90,-192,-40,343,-114,-249,282,372,331,310,-126,-282,
    212,122,36,220,175,-555,-677,-502,-636,-501,118,493,-48,-440,-660,-220,
    -36,656,639,61,382,154,346,403,215,374,69,-105,-93,0,-93,492,
    317,382,182,-747,-89,81,8,81,-974,-495,247,-142,40,486,422,113,
    324,312,446,628,591,154,-141,-239,-826,-648,-761,-1202,-1251,-607,-52,-125,
    -48,-206,-97,214,266,-40,-84,-12,-299,56,1349,965,448,254,-561,-359,
    -169,-339,60,242,84,96,608,862,455,68,-181,-96,-120,157,233,68,
    422,499,563,293,575,567,422,357,655,731,241,24,229,176,245,586,
    68,-44,-509,-1340,-1023,-477,-204,421,72,-148,248,-56,-336,-484,-905,-861,
    -412,320,188,176,152,-140,-268,-128,-284,-8,604,-147,39,1011,863,335,
    -59,-403,-359,-35,303,219,-590,-291,27,-107,-19,135,-542,-346,-211,-235,
    107,362,119,-195,450,-95,-254,175,648,366,171,393,330,449,863,437,
    568,302,-465,-270,-492,-500,-266,-373,91,428,-524,-639,63,-384,-468,-468,
    428,1106,1114,1225,590,142,194,-130,-764,-629,-807,-597,-225,-340,209,-280,
    -589,-565,-585,-272,-221,146,130,134,497,509,750,477,-39,-110,-446,74,
    252,-244,122,-106,11,386,709,492,189,189,-622,-358,-358,-326,173,688,
    47,-247,106,133,287,117,519,479,141,605,326,216,251,106,443,-274,
    -734,-855,-993,58,-282,-47,-219,-317,-450,-399,-15,-7,239,31,-78,403,
    152,101,234,-516,-724,-1154,-442,66,-168,-168,-289,-574,-246,-234,164,-242,
    -355,363,449,3,35,140,409,444,241,405,31,-7,-479,179,491,-467,
    -237,-502,105,66,-595,-400,-412,-311,-202,-143,587,501,62,-66,-66,-27,
    -124,58,209,652,434,310,31,7,-201,65,372,686,321,445,449,263,
    779,344,-7,-736,-732,-766,-151,-69,-42,-170,-646,-967,-1187,-553,309,958,
    533,919,776,-46,-274,-281,-339,-208,-370,-38,135,-806,-385,100,-57,-154,
    -559,-15,-77,913,1036,377,119,-412,-400,-361,-138,-315,-369,-177,-546,-680,
    -476,-972,-192,419,368,599,818,829,211,241,291,-142,-222,-230,-283,-7,
    544,253,-69,-65,-755,-448,-195,318,724,869,949,-210,30,210,-363,-417,
    -156,-221,229,-114,-661,-1039,-665,-584,198,1065,1092,576,-114,-259,80,145,
    -114,484,404,663,125,-240,-686,-537,-678,-308,-373,-118,255,11,247,388,
    460,167,152,376,646,72,45,-171,-95,-311,-258,-592,-357,600,284,368,
    402,0,-113,163,53,94,-417,121,200,-295,450,-15,-212,-761,-268,-37,
    -177,507,624,749,866,49,-344,124,124,578,-117,-294,321,-211,-324,-90,
    502,909,377,452,-520,-147,256,135,418,101,98,-346,-154,146,-116,-3,
    -429,-658,11,-22,139,470,188,-195,-733,-270,199,-187,165,311,-75,-157,
    -161,-533,-356,-255,281,679,318,217,765,963,547,18,-427,-790,37,355,
    516,535,-116,-771,-1317,-329,-362,-138,598,489,108,512,231,134,254,3,
    -56,-33,-332,3,242,-93,-701,-500,-126,-585,-3,-14,-93,167,141,137,
    245,-234,-357,-618,-495,-446,-37,130,487,658,319,539,152,-401,423,609,
    48,-334,-427,-14,144,560,-170,-348,-200,-389,77,229,137,77,-363,-166,
    -140,-11,85,-25,-214,-144,-125,-218,-133,177,469,-425,-269,-499,-51,292,
    -218,158,243,-602,-1130,-240,-531,188,361,291,306,0,22,25,-103,92,
    221,-460,-84,368,913,441,176,51,-305,-132,323,-183,-342,-378,-540,-400,
    -1021,-374,158,510,271,44,-135,-635,143,168,363,429,223,172,-220,-318,
    102,-256,-439,14,-234,-443,-479,889,809,270,-76,-435,-365,-277,146,819,
    522,-179,-325,-968,-277,354,398,295,-175,113,266,-259,-113,72,324,51,
    18,3,145,65,269,-7,-681,-491,-793,-495,396,949,742,447,-301,-439,
    -170,-43,399,962,635,221,210,-29,-159,-388,-439,-210,-32,-482,97,681,
    87,188,-264,-355,130,565,148,-61,354,-137,369,427,-57,-368,-101,777,
    639,390,-43,-690,-224,32,-169,166,191,-83,-451,-472,-202,119,-234,21,
    493,670,486,-32,-212,-93,-226,-659,-309,-691,-403,-111,338,420,-111,-133,
    -582,-420,165,136,309,344,-193,-412,-43,366,147,-154,-322,-480,-742,-365,
    -96,-64,-161,-247,32,150,-308,32,744,902,300,32,325,-39,414,843,
    379,-225,-471,-993,-1382,-589,-42,-10,-160,-207,-139,-42,313,239,367,213,
    424,609,641,652,438,56,-235,-548,-964,-868,-512,-88,188,-199,-679,-401,
    -106,-451,-653,-42,53,422,852,426,447,859,1018,188,-528,-145,-397,319,
    166,-148,-482,-382,7,21,364,502,683,-88,392,304,215,49,-148,-7,
    53,399,374,31,-332,-406,-201,-109,-88,123,42,321,84,-77,613,56,
    -155,133,-70,56,-190,415,436,17,-49,-390,-552,-752,-598,-661,-531,-302,
    -130,-203,-439,428,586,389,389,-91,-287,-301,21,-42,-389,343,164,-469,
    0,35,-329,-192,-157,-472,31,360,777,377,-272,-248,-83,-6,76,-83,
    -41,185,-80,55,415,394,-69,94,359,314,125,73,38,289,306,41,
    -27,-27,303,438,390,38,-609,-570,-90,34,125,-83,-403,-646,-125,670,
    535,198,-66,17,-159,-142,177,746,520,312,-121,-541,-173,-83,308,131,
    207,38,-110,-225,-48,-228,-765,-802,-577,89,283,110,338,611,255,276,
    -269,-362,721,673,645,-86,-493,-113,-200,103,158,37,-558,-579,-747,127,
    978,382,385,17,-82,-340,-729,-691,-547,-99,99,237,213,278,123,10,
    -20,17,223,267,-51,-161,463,312,-44,-257,-288,-329,-503,-342,-154,-150,
    99,-116,3,270,27,-123,-116,321,236,328,656,170,-47,669,406,-321,
    -198,198,266,157,-68,-522,-368,23,-163,-255,238,-68,51,562,126,-105,
    34,-180,200,554,-30,98,-47,244,102,-207,-543,-611,-95,-214,-95,-570,
    -159,-244,-722,-417,37,-162,-54,471,206,559,362,166,-233,145,281,148,
    629,213,375,680,71,-273,121,-240,-385,256,354,37,-239,-178,216,283,
    205,293,192,705,522,155,161,-283,-246,-266,-37,-434,-319,-346,-481,-605,
    -784,-531,-635,-511,-453,-268,403,90,-413,-493,-399,-265,-171,97,-43,600,
    26,90,224,57,3,-412,-301,-539,-586,-375,-462,-441,26,-60,50,50,
    163,444,779,407,504,581,123,197,597,587,250,150,33,-26,-403,-366,
    303,866,340,136,193,33,-203,-103,-542,-882,-682,-509,-59,-119,16,53,
    36,192,186,255,6,-249,49,444,405,209,-331,-457,-162,56,202,208,
    129,232,573,367,357,539,208,-86,-331,-228,251,162,211,274,23,-165,
    -109,-449,-122,234,250,283,359,349,396,620,197,-323,-445,-474,-520,-286,
    -108,69,510,-210,-576,-269,-253,-59,-256,-250,-506,-489,-177,0,36,302,
    374,200,65,-259,-98,108,-272,-22,337,291,239,350,324,26,-85,-160,
    -301,-301,-232,-29,399,500,45,-278,-474,-428,-339,-424,-71,-199,-150,349,
    -241,-342,-88,-215,-603,101,283,-32,635,391,205,430,345,-312,-354,55,
    328,165,344,182,-292,74,169,-263,156,-25,129,298,337,522,-240,185,
    603,282,233,48,-149,249,103,-288,-294,-379,-246,-25,-252,-404,-119,-77,
    -181,-129,158,352,158,530,371,-74,200,32,-242,-393,93,100,-9,-106,
    -96,-203,-219,-116,-170,19,-16,228,70,32,-225,-112,-38,6,-86,-652,
    -620,-263,-208,-41,186,539,590,391,240,218,25,137,121,-64,54,-54,
    -141,-41,38,221,-76,-134,12,19,175,-54,28,-38,6,310,335,-309,
    -338,108,-67,-258,73,95,63,583,328,-401,-360,-31,-31,-229,-181,-487,
    -493,-111,350,340,206,-155,98,-174,-505,-330,19,495,193,-50,235,352,
    -152,114,82,6,177,9,82,-53,133,142,-133,240,76,-240,-110,44,
    101,202,-79,-148,-199,72,113,-12,-123,-142,-277,-221,233,347,243,271,
    157,88,-69,40,88,-85,283,453,141,-440,-658,-506,-289,-232,-223,-336,
    -213,-223,-276,-179,-6,185,-106,65,3,182,492,-72,-43,-3,150,335,
    131,37,-282,-84,-97,-598,-353,-500,-25,319,328,275,-59,53,-275,-262,
    -271,-356,-190,237,284,-37,446,418,190,34,-249,74,24,137,258,49,
    84,-348,-404,-547,-441,143,55,55,394,195,74,-257,-245,152,394,62,
    37,363,9,43,176,77,-136,105,415,300,133,616,365,-49,-95,-328,
    -436,123,-114,-27,-3,-720,-411,-339,37,370,132,-18,-27,305,216,-114,
    -172,-37,-107,-101,271,36,30,61,104,-301,-252,-166,-73,236,27,-98,
    -159,-89,-270,107,-9,-119,343,294,221,309,552,282,67,251,36,-12,
    61,12,-67,67,61,-85,-257,21,397,556,464,42,-143,-226,-100,-174,
    116,88,-164,-290,-537,-323,-143,-9,201,-15,51,182,76,371,280,173,
    -3,-608,-657,-231,-152,-145,-45,270,-206,-519,-240,-261,-63,-148,151,160,
    455,-72,-379,-81,-106,-212,-445,-115,87,60,154,157,217,323,142,-117,
    -217,151,-90,108,81,60,-36,-471,-395,-3,66,0,-36,-69,253,-3,
    -66,153,180,385,340,265,159,-189,6,-45,-120,-102,-48,87,-21,54,
    -114,-93,-42,-99,48,144,-462,-249,80,125,38,-260,-293,-233,329,152,
    -296,-143,-203,-317,-56,-56,-152,415,313,-119,-2,-65,104,337,582,471,
    199,95,77,110,202,-14,-11,363,107,-62,77,-211,71,223,187,392,
    324,2,-71,107,249,196,-59,89,80,-195,74,130,-103,-94,38,-56,
    -409,-417,299,207,-168,5,-150,41,-224,-390,-396,-224,53,11,-50,26,
    14,-304,-256,280,277,100,38,-185,123,109,64,67,-306,-206,-356,35,
    382,126,-47,-79,120,176,326,429,132,-123,-120,49,-334,-719,-123,-96,
    -93,-49,-155,-49,-43,5,-152,-64,-210,49,-11,-49,280,29,-84,-254,
    -321,-301,-46,-11,222,338,189,265,-58,-8,35,-428,-29,131,67,119,
    288,-69,-104,-46,-122,-23,104,107,-148,14,5,14,-139,-122,-278,-246,
    -380,-635,-537,-354,-168,150,87,0,139,275,307,243,330,46,-2,269,
    434,474,410,376,407,-86,-387,-572,-329,138,620,415,51,323,245,135,
    -43,-253,-80,103,31,146,172,54,-143,115,-48,-281,-143,-25,129,161,
    54,-250,-203,37,272,490,275,-220,-490,-120,223,203,103,240,426,315,
    97,-28,-271,-291,-240,-177,100,177,80,22,205,108,-271,-576,-716,-119,
    -137,31,256,-105,-37,-76,-28,-56,227,242,244,176,415,637,159,230,
    164,-190,-56,-82,-244,-144,-374,-354,-374,-244,-105,-323,-110,-19,-119,-402,
    -107,-39,59,212,144,79,209,133,22,-220,-345,-48,25,-243,-2,440,
    296,245,-5,79,14,90,-45,93,245,138,104,33,357,447,-123,-225,
    -70,-166,137,250,-11,-255,-75,-22,53,-30,-362,-421,-381,-300,-227,-100,
    -112,-117,-22,-78,-257,-305,-445,-139,-120,-282,-363,-16,67,134,136,47,
    198,92,136,147,368,407,460,532,200,119,97,-287,-183,-139,-158,-33,
    -130,-66,30,108,139,-175,-236,-77,-2,-50,83,-205,-66,122,172,324,
    227,255,354,194,127,-60,-88,44,-35,0,-102,-354,-290,-342,-251,-254,
    -207,-52,-157,168,-63,102,60,2,30,143,234,79,206,520,286,217,
    44,-176,-245,-134,-272,-330,-200,-109,38,-93,305,109,41,-10,-27,-200,
    -235,115,90,95,320,293,271,123,-84,-5,-73,35,207,292,237,35,
    158,38,-87,-300,-92,-111,-243,10,-281,19,-35,-51,-5,-130,0,141,
    144,264,212,68,38,-54,32,160,114,-135,5,-5,54,-157,-149,16,
    -130,-306,-40,-27,-40,-119,-311,-81,75,316,135,200,465,322,-137,-32,
    -121,-48,148,-213,-175,-105,-5,-145,-280,-299,-288,-40,-29,-83,107,393,
    396,218,360,498,325,425,196,338,134,-158,-268,-284,-48,-153,-311,-499,
    -445,-445,-348,-244,-77,241,337,190,262,-40,61,-115,-264,-34,-238,74,
    -187,-133,0,-251,-72,-122,-64,-213,-256,-74,29,157,-55,-23,31,0,
    -207,-455,-173,-311,-21,85,18,39,82,66,188,263,523,321,-111,100,
    140,114,103,-87,-18,18,-392,-267,-304,58,222,-2,92,50,39,441,
    237,235,224,-79,-287,-245,163,271,232,-31,92,-105,-218,-15,18,79,
    -171,-181,-305,-31,73,199,60,-110,-247,-402,55,86,175,380,343,391,
    217,141,154,91,86,125,5,-52,-107,20,264,-20,-28,-60,-13,175,
    -54,-101,250,261,-47,-143,-15,41,91,-234,-169,-216,-245,-23,166,276,
    299,-98,-317,-101,-54,163,88,33,205,15,-179,-171,-168,-173,62,-233,
    -243,-31,217,49,-41,126,28,-33,64,279,269,121,-15,-41,-144,43,
    -33,-5,-23,116,154,77,-245,30,100,36,0,-38,-15,-23,-41,-105,
    -362,-146,-149,-146,97,123,136,123,300,241,333,320,87,-48,-238,-205,
    25,-356,-253,-105,-307,-128,-192,-115,-33,-30,196,127,127,-2,143,324,
    222,102,-2,61,132,-86,-119,-91,104,7,73,-25,53,134,-83,-221,
    -144,-43,-150,-104,-60,127,63,119,-12,-73,-124,17,40,-124,129,324,
    286,200,220,519,417,-98,-103,-75,32,-32,50,68,22,-78,-217,-338,
    -277,-204,-249,-83,-20,-20,-128,25,100,27,-2,-17,-166,-216,-2,37,
    145,213,118,170,-52,-286,-223,-10,-155,-102,97,155,238,72,-147,-142,
    -312,-85,-162,162,242,185,127,99,237,102,-37,-17,204,22,57,94,
    159,107,94,-27,-59,-378,-293,-94,-94,-24,17,49,166,79,0,-268,
    -350,-315,-469,-270,-62,-9,163,198,-121,-61,-7,-52,12,-86,94,-175,
    -291,-111,-101,-9,-222,-274,-167,-133,-120,-244,-140,-27,71,66,86,93,
    9,34,219,103,211,132,51,54,-221,49,-108,-115,-122,51,39,-66,
    51,139,299,321,17,7,78,107,237,146,31,88,141,70,63,190,
    127,-24,-83,-117,-129,-178,-90,75,73,82,-53,-151,99,99,-75,70,
    -109,0,131,60,75,102,-77,-177,-177,-242,-123,-152,72,116,257,181,
    -123,-196,-21,99,179,-135,-31,137,-4,-87,41,181,161,-19,33,-33,
    45,188,7,195,84,-142,-151,55,-57,-72,-120,-240,-33,-4,-36,-105,
    -52,86,-21,-168,-158,-40,203,309,110,-117,-4,16,-76,-194,-256,-215,
    -232,-47,-148,133,298,52,64,193,47,-81,-26,164,136,333,76,-100,
    -57,-159,-242,-161,-204,-185,-57,-109,-116,-263,-104,-42,-54,-161,-47,268,
    173,49,303,83,-37,-14,-18,80,108,-42,-85,7,-120,-196,-205,-54,
    141,16,141,212,278,233,-7,49,16,-106,169,183,162,89,138,200,
    -75,-30,32,35,4,44,-70,-82,-32,-23,-176,-107,-60,-68,154,28,
    -51,107,23,147,77,53,51,-7,95,-32,-42,175,23,-161,-58,-88,
    -79,-137,-156,-123,-88,-102,-153,-256,-176,-151,-118,74,137,274,232,237,
    397,452,438,262,334,355,296,88,-32,83,11,-143,-206,-185,-145,-55,
    -57,-80,-154,57,175,69,64,-78,46,-69,-196,-200,-115,-64,-241,-205,
    -108,-257,-124,-59,-75,266,384,211,232,112,-64,-144,-91,-98,59,144,
    94,11,-201,121,-84,13,-73,93,169,77,102,304,406,148,228,91,
    118,-15,0,-22,114,159,70,-168,-102,-4,-348,-218,-40,-182,-111,-109,
    -197,88,-81,-183,-97,-136,120,81,-81,-65,-194,77,154,147,172,40,
    -54,40,-192,-287,-42,-97,31,-20,-158,-424,-374,-169,-69,-266,-105,63,
    45,74,29,146,182,128,123,62,47,146,60,17,-101,114,141,47,
    127,35,-91,-100,-145,-127,98,-76,-40,140,127,-8,-136,-205,-64,-104,
    -140,-221,-176,66,102,20,100,53,20,-46,-195,26,-104,137,55,80,
    42,-97,-195,-82,57,130,257,71,19,186,8,-128,-53,-19,75,39,
    -4,-81,-79,-192,84,269,108,187,-61,-94,66,-46,-17,-94,-132,8,
    52,96,48,46,-81,-145,-112,-61,114,-90,180,188,122,10,-140,-107,
    -157,-168,-63,-17,63,74,111,-61,-113,-131,-87,-78,-212,91,107,76,
    -4,-69,-4,32,-30,-67,-80,-276,-265,-237,-191,34,36,119,317,393,
    302,145,-23,110,28,-60,26,-78,-69,28,-43,-125,-262,-136,-82,-28,
    73,190,302,285,82,-136,-64,-69,-99,36,77,-125,-32,-43,105,180,
    27,0,90,122,258,199,62,270,100,-51,-206,-30,251,-55,-51,-27,
    124,205,8,119,188,145,128,96,66,-89,-162,-42,-106,-181,-326,-245,
    -66,-127,-172,-172,-140,-132,-31,-114,-68,236,110,176,70,-91,-129,-63,
    14,-14,157,182,106,42,-8,-122,6,-107,-260,-158,-90,8,-57,-86,
    21,44,0,-29,-67,78,141,2,-67,35,27,73,25,-105,44,56,
    -23,-79,159,140,84,-8,62,14,-142,-83,-247,-23,-20,-138,-79,-14,
    106,89,110,167,45,-16,-2,-83,60,25,-91,-45,108,-35,-208,-66,
    -31,24,145,106,-70,112,147,87,174,93,128,60,4,-70,12,89,
    145,103,99,113,-64,-120,-148,-2,-18,18,95,95,140,37,-2,-63,
    -33,16,134,94,144,350,65,24,78,-24,-22,-61,-141,-49,-90,55,
    -213,-283,-73,-57,-186,-112,-73,67,-16,2,151,79,47,-44,2,-49,
    -65,-155,-106,-228,-165,-199,-30,-146,-67,-101,-199,-156,-52,-18,-172,-36,
    52,73,-18,146,58,44,40,24,-12,97,188,36,2,99,-36,-64,
    -36,-32,99,-42,-155,-161,92,-12,-52,-133,-52,52,-102,56,102,300,
    102,120,249,34,44,-10,-110,-124,20,-40,-86,-90,-32,-42,-36,-44,
    -86,-6,-84,-44,-66,57,165,-7,-3,-195,-75,-43,9,-65,-203,5,
    77,77,175,230,119,165,139,105,127,25,-25,190,9,101,162,120,
    184,-25,-63,-172,-168,89,31,154,178,85,-39,-69,-57,-45,-179,-404,
    -163,-67,43,3,3,-47,11,19,31,92,72,310,125,88,253,133,
    -7,-219,-196,-109,-92,-56,-90,3,68,-13,-13,-29,-1,89,33,-68,
    -158,17,107,39,25,76,148,29,19,13,-64,-112,-112,-46,44,-1,
    -108,-75,-77,-149,-153,-40,-116,-31,81,60,-170,-110,-145,-249,40,104,
    117,38,-34,-34,-19,-55,0,84,183,163,-26,-140,21,-59,-26,34,
    -107,-19,-61,-72,49,47,90,-186,-128,134,17,61,19,-32,132,70,
    28,105,42,84,68,-1,32,82,1,-83,15,40,-114,-262,-205,-19,
    -20,55,-76,-142,-24,30,62,49,91,26,123,-75,15,-64,-159,-98,
    -230,-3,-15,-160,-251,-145,-64,28,30,18,1,60,-58,-120,-64,-86,
    -92,-5,45,22,-48,-125,-176,18,99,-41,18,105,73,5,39,-29,
    39,28,-16,52,74,112,128,255,132,263,121,11,210,158,219,76,
    7,-27,-63,-37,-7,65,100,92,7,-72,1,-126,-59,-131,24,107,
    -31,-20,-81,-22,-151,-205,-62,-66,-188,-51,108,22,186,215,-7,36,
    16,82,57,46,12,1,31,-47,-86,0,-34,-111,-102,-84,119,65,
    194,142,162,188,175,239,64,78,91,18,-40,12,-5,-87,-111,-151,
    -69,-178,-242,-65,-38,-36,-156,36,159,45,-19,-23,-103,-112,-43,-74,
    -61,-63,-45,-97,-74,34,-54,-216,-204,-59,-93,-93,-124,-169,14,-93,
    -147,-27,-7,39,-12,32,122,100,102,-34,17,104,190,206,57,7,
    57,53,-55,-28,103,107,51,51,128,278,210,237,339,274,242,140,
    187,39,3,74,-105,-19,-128,10,-49,-44,-14,-90,-37,-8,17,88,
    46,-69,-14,131,115,-69,-95,-93,28,-77,-146,-173,-8,-74,-98,-22,
    -12,35,-135,-165,-96,-65,33,119,156,230,159,101,21,61,61,29,
    10,-35,28,21,6,-64,-103,-110,-103,-89,36,76,20,-156,22,74,
    27,113,114,233,167,179,-67,-163,-34,-72,-95,-147,-157,-176,-102,-79,
    -128,-112,-126,-12,-131,-8,162,-25,-100,17,134,-37,-96,-120,-82,-31,
    6,-10,43,209,24,58,61,-56,18,-8,66,68,46,51,-95,-23,
    -63,-94,-56,-162,-27,82,-3,-20,58,269,134,71,167,93,190,112,
    51,137,66,45,91,-45,73,0,-95,-28,-135,-84,-35,-159,-82,118,
    -77,-120,-69,-13,-33,-158,-104,55,-40,-124,26,101,45,-5,-89,-92,
    -107,-127,-43,-126,-47,-104,-3,-13,31,23,6,60,110,149,21,33,
    102,130,-13,-16,-15,-20,55,53,28,-86,-203,-48,1,-84,-68,129,
    73,-96,4,74,-38,97,44,36,87,28,-11,-51,-9,-47,-72,-72,
    -132,-49,-49,-196,-24,-11,-102,-247,-182,-36,-83,-146,0,11,16,57,
    -37,-13,29,108,208,54,-29,96,94,-98,-98,63,27,-55,-35,26,
    -16,19,60,4,66,125,113,271,203,211,250,141,129,84,45,-16,
    -60,32,-17,-170,-93,-61,35,8,-72,77,77,48,83,46,27,9,
    14,-22,-28,-27,-46,-75,-51,67,-24,-1,-70,-51,20,6,12,100,
    142,11,-32,-30,-25,-44,-12,-44,-41,27,134,140,54,12,49,20,
    27,14,34,-4,-49,46,52,-25,-66,-87,-19,-66,-87,-4,-34,148,
    204,41,-33,36,-37,-45,-142,-52,25,-132,22,-15,74,45,-130,-146,
    -40,58,0,-48,12,116,81,28,-34,46,0,-23,-61,-31,39,-43,
    -67,-7,39,14,-79,-208,-155,-42,-118,-105,-171,-108,-49,-149,-82,-184,
    -91,0,-12,-66,-58,-114,-109,3,80,143,-68,-58,44,60,64,-64,
    6,77,-1,-58,-33,158,201,96,59,142,145,47,56,55,50,39,
    -110,-231,-62,39,27,-27,48,77,15,53,-50,105,149,140,80,27,
    105,136,28,-59,-34,-33,-91,-68,-133,-200,-84,-68,-15,52,49,15,
    -24,4,86,-12,-55,-25,138,126,16,-115,-54,-57,-221,-227,-99,-25,
    -49,-61,40,51,89,-16,-31,62,59,50,-17,50,104,98,5,-8,
    -71,-99,-32,59,7,-22,-44,63,-4,-19,-60,-98,-19,11,69,41,
    11,-17,100,105,-50,-87,8,47,-32,-94,-87,-85,-39,-82,-42,97,
    122,63,-5,10,83,95,2,-8,98,114,-13,-17,67,118,33,-11,
    -5,30,102,-20,27,-8,-32,-59,-136,-157,-77,-45,-53,-87,-11,59,
    -59,-2,14,121,-71,-110,4,-31,-46,-63,-83,-47,34,-23,-38,-30,
    0,21,-2,8,168,257,189,169,165,205,114,-44,2,70,84,108,
    0,30,-15,-1,-67,-58,-84,1,18,54,57,7,54,7,45,0,
    -83,-96,-55,-110,-51,-104,-144,-175,-39,-90,-75,24,67,72,62,39,
    94,86,57,-14,-18,63,9,-77,-1,2,19,61,15,33,79,74,
    98,124,127,160,90,81,61,145,20,-48,-6,-48,26,-100,-82,-72,
    9,102,-8,94,38,86,36,6,65,95,48,15,27,13,69,30,
    -51,12,-63,-100,-17,-96,-55,-79,-112,-22,-4,-50,-98,-134,-138,-100,
    -15,-90,-43,-5,62,61,65,72,-58,-64,-80,-73,-13,8,-44,-23,
    -17,-81,-9,9,-1,44,63,-4,40,59,-52,-54,-79,-134,-121,-148,
    -164,-206,-99,-121,-82,-52,-57,37,-32,1,8,68,14,36,-37,52,
    122,77,-73,-56,-36,-95,-108,-81,-57,-77,-33,-34,48,-2,-47,-3,
    131,126,10,91,231,221,164,45,87,106,3,83,63,18,30,18,
    33,-58,-83,-6,23,-88,-151,13,47,-6,-23,55,73,26,31,36,
    156,60,-35,43,45,-52,-107,-41,15,-50,-137,-70,71,105,-29,-48,
    97,106,-11,29,51,-12,9,-15,-6,5,-28,-71,7,68,3,-11,
    -30,9,46,-30,52,20,-37,95,46,29,6,91,82,-23,-21,-26,
    15,10,-43,-12,-49,-12,-120,-185,-7,-53,-86,-165,-42,24,-20,-44,
    -77,-31,-147,-170,-118,-78,-48,-95,6,46,56,25,83,109,61,104,
    108,6,-84,11,88,52,-66,-54,26,-18,-79,27,101,-25,-87,-12,
    97,110,12,23,77,36,81,-12,-4,97,72,58,62,14,-63,-147,
    -54,-13,-71,-90,-65,-55,6,35,-6,-4,11,134,53,46,59,85,
    126,75,15,13,56,131,31,19,78,68,58,25,96,14,-78,-72,
    -46,-70,-48,-6,70,98,-7,48,-19,-21,66,20,-18,-46,-27,29,
    1,53,-43,-82,-159,-118,-100,-138,-32,-125,-186,-63,48,-70,-72,20,
    -4,-106,-38,75,-40,46,76,25,128,63,-2,-11,-52,5,-77,-52,
    53,-1,105,96,-20,9,39,4,-24,-59,-14,20,30,29,33,37,
    94,-94,22,88,-91,-87,-42,-41,-62,-119,-102,-23,3,-23,-68,-93,
    24,25,104,57,29,168,-24,0,50,-15,10,86,-29,-18,32,-26,
    54,63,63,-25,-74,59,-10,48,83,-63,34,68,35,-25,-95,69,
    92,-6,97,48,21,137,56,-65,-37,37,-136,-56,37,9,12,-23,
    25,-1,0,-115,-45,0,-67,-46,-17,28,-7,-1,7,4,-3,-76,
    -14,-66,-75,-13,-77,-111,-105,-56,-75,-25,-96,-86,-8,-14,-22,51,
    -25,28,49,39,-3,19,-100,-119,52,1,1,-66,-27,-24,2,-14,
    -92,4,-4,-90,57,-38,9,19,38,17,3,83,9,1,39,13,
    -2,-4,23,59,-20,24,5,-6,98,24,-55,-2,53,25,-26,56,
    12,-21,27,-20,22,76,40,-8,59,81,43,78,80,81,90,36,
    28,81,59,43,-24,44,8,78,30,-12,-21,-22,1,-1,21,33,
    86,20,49,97,24,89,40,25,53,29,29,-36,26,0,-130,-135,
    -50,-7,-31,-68,17,79,12,-114,-23,-25,-18,56,29,29,39,4,
    -31,-45,-36,-51,-117,-86,-93,-74,-47,-80,-30,-64,-14,-63,-21,-13,
    -17,16,1,-30,54,43,-12,60,60,45,-72,-22,13,5,42,83,
    41,38,45,-11,-55,12,-15,-21,-50,-36,80,41,61,-15,77,79,
    -50,-65,35,65,-35,29,23,20,-53,-52,-21,-95,-63,-74,-113,-19,
    27,-10,-56,-14,34,5,-5,-25,-34,52,52,79,94,61,35,32,
    71,7,62,-13,-14,11,-34,33,18,51,29,24,-57,-5,20,33,
    -8,-43,0,34,63,115,73,51,78,-40,33,38,32,-16,-35,-20,
    -24,-25,-46,-113,-44,-8,-17,0,18,47,60,19,-42,-5,-5,-33,
    -9,-33,19,-51,-96,33,-1,-28,-86,-111,-32,-76,-26,30,-23,34,
    -3,-22,-48,-38,15,3,-10,19,49,23,43,30,8,40,-21,-64,
    -77,-28,-65,-77,-36,-54,-17,53,5,-17,16,25,-12,-46,33,66,
    40,68,62,19,10,-49,-10,4,0,73,24,11,89,10,0,0,
    -52,-33,-46,-104,-42,3,26,-6,15,23,-23,-41,-17,11,-60,-64,
    -17,13,12,-22,-43,-23,-11,29,10,-31,-3,-10,35,40,24,18,
    -22,-40,-29,22,67,74,39,63,46,-12,-13,24,11,6,-76,-12,
    0,-34,-17,-56,-24,-46,-53,-47,18,0,-41,-50,-61,-22,-15,-2,
    -53,-25,-9,-64,-81,-63,-30,-3,-30,-60,30,0,39,-2,-10,18,
    21,66,12,11,91,41,-19,8,21,32,-21,-31,57,61,8,19,
    0,46,12,-44,-5,-21,-38,16,32,63,63,64,81,44,10,21,
    -1,-31,22,41,13,8,-32,-24,-27,-95,-70,-22,12,24,-22,39,
    56,20,68,51,47,18,32,56,119,114,92,63,41,28,7,45,
    14,41,-27,-21,-17,2,81,30,17,29,46,18,19,-7,-4,-18,
    -28,-32,-58,-14,-3,-34,-69,-9,67,-9,-21,-9,-9,4,-73,-24,
    -26,-4,-91,-78,0,-10,-4,26,26,13,26,-52,-11,56,34,0,
    1,-55,-26,-44,-57,-67,-67,-78,-99,-42,7,6,-32,-81,-65,-9,
    -24,-66,-63,7,39,31,0,-18,15,54,-16,-31,1,3,25,-42,
    -40,-15,-53,-7,-27,-8,-5,-25,-9,-17,48,1,10,68,42,24,
    2,27,-14,-1,-2,-20,48,26,-4,62,42,9,54,-37,-61,-16,
    0,7,-9,6,28,21,2,-39,-3,-3,-24,-9,11,60,12,4,
    24,27,33,1,1,2,24,14,3,53,26,38,-9,20,61,75,
    63,-20,32,52,23,34,38,23,2,4,-40,-31,26,-25,-44,-101,
    -76,-37,-65,-37,-37,22,23,-58,8,49,18,19,-28,-8,22,-16,
    -60,22,9,-5,2,-45,-14,-22,-37,-60,-36,-14,-7,-44,4,31,
    43,-7,12,51,10,2,21,20,36,44,37,13,12,37,-41,2,
    5,-9,19,24,59,42,-20,-16,13,14,11,-24,-49,-42,-8,-6,
    17,21,29,67,-25,21,67,55,16,14,39,33,8,26,-2,-8,
    -14,-62,-44,-7,-15,-45,-54,-43,-2,19,25,0,47,19,36,20,
    34,39,-17,-33,-10,27,-18,-74,-75,-53,18,2,-31,-20,-7,37,
    6,23,6,11,-14,-2,47,-7,10,3,0,2,-2,-25,-49,-31,
    5,17,-19,-41,-32,24,21,-10,-12,7,35,22,-7,-8,-32,-71,
    -7,46,-3,-39,-57,-21,42,38,-5,-45,-61,13,7,-23,7,-7,
    19,-21,-14,-1,-33,6,-4,47,26,-50,-3,17,75,46,7,-24,
    -52,0,18,-4,-11,8,-5,-26,33,5,-9,21,38,9,-14,0,
    -12,41,6,-5,-44,-4,25,40,-23,-120,-93,-9,6,-47,-47,40,
    29,-4,0,-2,24,22,36,64,50,-19,-60,-19,17,41,54,0,
    24,30,33,-10,-17,-29,14,42,22,-11,-43,-33,-12,-15,-26,-60,
    -54,-2,13,14,-3,-34,-39,-11,35,26,-11,9,55,43,-2,-20,
    -4,-19,-41,2,24,-24,-46,-13,-6,18,4,-41,-46,-24,-4,-11,
    -4,40,26,32,36,6,-18,-7,3,44,15,12,-34,-28,23,31,
    -35,-71,-35,-15,-7,-29,-70,-15,34,17,2,-9,-15,-33,-10,3,
    5,-25,-12,12,47,60,86,10,-7,28,58,50,20,34,49,55,
    35,31,22,6,9,8,-5,-13,-38,26,75,58,19,-32,-14,11,
    50,-31,-53,8,19,11,0,12,-4,-45,-42,-46,-33,-29,-47,-9,
    24,48,1,-40,-12,13,39,15,-41,-25,20,34,18,-2,-9,-23,
    -34,-40,-15,-13,-37,-7,5,-6,11,0,20,21,14,7,-29,30,
    47,15,10,0,3,14,18,10,-31,-18,-13,-9,-23,-17,-22,-51,
    -32,6,-10,-16,-7,18,19,19,27,49,32,-9,-19,-33,-18,-16,
    -23,-11,-11,6,-17,-17,10,11,-16,-41,7,26,56,42,37,19,
    28,27,-7,2,-5,-29,-23,-12,1,3,2,-21,-30,17,3,-7,
    -9,-11,11,3,14,25,46,28,-1,4,12,2,6,1,-17,-6,
    6,-17,0,8,-18,-3,-8,-1,4,-17,18,27,20,19,-18,-16,
    23,38,29,28,13,0,27,10,-4,-5,9,6,-1,21,24,-6,
    -21,-4,0,-1,-8,-26,-20,-8,-14,-2,-13,5,29,-5,-26,-13,
    4,13,2,-6,20,-3,-41,-24,-15,-10,-30,-42,-26,-36,-28,-17,
    -28,-1,19,-11,-19,-12,0,31,9,-2,4,3,31,34,-1,-5,
    -34,-54,-35,-3,-6,0,14,18,15,30,0,-3,24,14,-9,-1,
    41,39,17,-2,-4,5,5,-2,-1,-2,-6,-13,13,8,4,-5,
    -17,19,10,-1,-9,-29,-7,20,27,-8,-16,11,11,0,-21,-25,
    -8,-12,-13,-11,-13,-16,-1,24,30,19,15,6,21,14,-22,14,
    38,4,-5,-15,-3,-3,-11,1,21,-12,-40,-32,-16,25,18,1,
    -10,7,30,29,-1,-9,-7,24,11,-41,-46,-9,9,-16,-5,-10,
    3,-22,-34,-2,0,-21,-22,2,20,9,-3,-9,-4,17,-6,-13,
    -10,-20,0,8,-1,-2,-2,-10,-10,-11,-6,-4,-5,5,2,15,
    10,2,10,6,11,-3,-7,23,19,-2,7,5,12,22,4,15,
    0,-18,-2,6,26,21,-7,0,1,31,12,-29,-22,3,-1,-18,
    -10,5,-1,2,-5,0,6,-7,-2,-8,0,13,16,20,29,22,
    7,-2,7,17,16,13,12,9,14,6,-2,-3,9,4,1,2,
    27,5,-3,11,4,13,-9,-6,12,3,-9,-7,-20,-2,0,-6,
    -24,-29,-10,-17,-18,-10,3,-3,-19,-11,3,-3,-18,-32,-13,8,
    1,0,-7,-5,0,1,-13,-12,-12,-17,-8,-11,6,14,4,1,
    -2,15,10,-9,1,2,7,3,6,11,11,7,-15,-18,0,6,
    8,4,13,28,14,20,25,11,0,-7,-10,5,5,-12,-8,-5,
    -5,-6,-10,-4,-7,-11,2,-1,9,15,13,6,-9,0,0,-4,
    2,0,-3,-12,1,18,0,-7,-9,3,12,5,4,0,16,24,
    10,0,14,9,6,1,0,2,-7,-4,1,11,10,3,-10,-7,
    0,6,-2,-12,-4,-6,-11,-11,-15,-15,-9,-16,-16,-4,-7,-15,
    -11,-10,-16,-12,-14,-5,-2,-6,-12,-4,7,12,0,-3,0,12,
    11,-8,-5,0,5,2,-3,-6,-11,-12,-5,-3,3,-7,-17,-5,
    3,12,7,1,-4,7,19,9,-2,2,8,3,10,15,13,8,
    5,5,2,0,2,0,6,1,0,0,2,0,-1,-3,-9,-3,
    1,0,1,0,0,4,3,10,6,3,4,6,10,13,8,0,
    1,-5,-7,-4,-10,-2,-3,-8,-4,-4,2,6,6,5,4,7,
    12,12,15,14,3,-4,8,6,1,-4,-12,-11,-9,-5,-11,-7,
    -3,0,-8,-12,0,2,-6,-6,1,3,-2,-6,-5,-1,4,3,
    -6,-2,-2,-1,3,-1,0,4,0,-2,0,-4,-7,-4,0,0,
    -1,-4,2,5,8,4,-1,4,4,2,-3,0,5,9,3,-2,
    -2,-9,-9,-2,1,4,-3,-9,-4,0,2,0,-4,-2,-2,0,
    2,2,5,5,3,0,0,3,5,3,2,2,0,1,6,4,
    0,-2,-6,1,5,3,0,0,3,3,3,0,0,0,0,0,
    0,3,3,0,0,0,0,-1,-2,-3,-3,-4,-4,-2,1,1,
    -2,-4,-4,0,4,1,-1,0,0,1,1,2,2,0,-4,-5,
    0,1,0,0,-1,-1,0,0,0,-1,0,-1,0,0,1,0,
    0,0,0,0,0,0,0,0,0,0,1,1,-1,-1,-1,0,
    0,-1,-2,-1,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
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
        hasSignals = !IsCar || Is(IsCar, model);
        if (Is(IsMonster, model)) hasSignals = false;   // у монстр-траков без поворотников и аварийки
        bare = Is(IsPlane, model) || Is(IsHeli, model) || Is(IsBoat, model) || Is(IsBmx, model) || model == 432;   // 432 = танк Rhino
        // багги и самоделки: панель как у мотоцикла
        // 424 BF Injection, 568 Bandito, 571 Kart, 539 Vortex
        // открытый и аэропортовый: 457 Caddy, 485 Baggage, 530 Forklift, 531 Tractor,
        // 532 Combine, 572 Mower, 583 Tug
        static const int OPEN[] = {424, 568, 571, 539, 457, 530, 531, 532, 572};
        for (int id : OPEN) if (model == id) hasLock = hasSignals = false;
        // аэропортовые (485 Baggage, 583 Tug): замок есть, поворотников и аварийки нет
        if (model == 485 || model == 583) hasSignals = false;
        // поезда и радиоуправляемые модели: замка и поворотников тоже нет
        static const int RC[] = {441, 464, 465, 501, 564, 594};
        for (int id : RC) if (model == id) hasLock = hasSignals = false;
        if (Is(IsTrain, model)) hasLock = hasSignals = false;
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
    Log("load: старт v100", "w");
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
    SYM(IsTrain,   "_ZN10CModelInfo12IsTrainModelEi");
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
