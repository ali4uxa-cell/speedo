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
        Poly(x[i]+ox[i], y[i]+oy[i], x[i+1]+ox[i+1], y[i+1]+oy[i+1],
             x[i]-ox[i], y[i]-oy[i], x[i+1]-ox[i+1], y[i+1]-oy[i+1], *p.c);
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
        if (mine != lockCar)
        {
            if (lockCar && *(uintptr_t*)lockCar == lockType) SetLock(lockCar, false);
            lockCar = mine;
            lockType = *(uintptr_t*)mine;
            unlocked = true;
        }
        SetLock(mine, !unlocked);
        return;
    }
    void* ped = FindPlayerPed(-1);
    if (!lockCar || !ped || *(uintptr_t*)lockCar != lockType) return;
    const float* a = Pos(ped);
    const float* b = Pos(lockCar);
    float dx = a[0]-b[0], dy = a[1]-b[1], dz = a[2]-b[2];
    bool near = dx*dx + dy*dy + dz*dz < 6.0f*6.0f;
    SetLock(lockCar, !unlocked && !near);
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

static float LockLift()     // дужка чуть проскакивает конечную точку и возвращается
{
    float t = lockT - 1.0f;
    return 1.0f + 2.70158f*t*t*t + 1.70158f*t*t;
}

static CRGBA LockColor()    // закрытый красный, открытый белый
{
    return { (uint8_t)(RED.r + (WHITE.r - RED.r) * lockT),
             (uint8_t)(RED.g + (WHITE.g - RED.g) * lockT),
             (uint8_t)(RED.b + (WHITE.b - RED.b) * lockT), 255 };
}

// значки под кругом, формы сняты с образца по пикселям (u = R/78);
// если задан shade, все части рисуются этим цветом (обводка)
static void Icons(float cx, float iy, float R, bool lights, bool engine,
                  const CRGBA& car, const CRGBA* shade)
{
    static const CRGBA OFF  = {100,101,103,255};   // погашенные фары и полоски
    static const CRGBA DARK = {38,38,40,255};      // двигатель заглушен
    const CRGBA& cc    = shade ? *shade : car;
    const CRGBA& lamp  = shade ? *shade : (lights ? WHITE : OFF);
    const CRGBA& lines = shade ? *shade : OFF;
    const CRGBA  li    = shade ? *shade : LockColor();
    const CRGBA& ei    = shade ? *shade : (engine ? WHITE : DARK);
    float u = R / 78.0f;
    auto Box = [&](float x, float x1, float y1, float x2, float y2, const CRGBA& c)
    { Rect(x + x1*u, iy + y1*u, x + x2*u, iy + y2*u, c); };

    float x = cx - 51.0f*u;                        // машина: крыша трапецией и корпус
    Poly(x - 5.2f*u, iy - 3.1f*u,  x + 5.2f*u, iy - 3.1f*u,
         x - 4.3f*u, iy - 6.1f*u,  x + 4.3f*u, iy - 6.1f*u, cc);
    Box(x, -8.0f, -3.1f, 8.0f, 0.9f, cc);

    x = cx - 17.5f*u;                              // фары
    Box(x, -10.5f, -6.1f, -0.5f, 5.9f, lamp);
    for (int i = 0; i < 3; ++i)
        Box(x, 0.5f, -4.1f + i*4.0f, 10.5f, -2.2f + i*4.0f, lines);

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

    x = cx + 52.5f*u;                              // питание
    Band(x, iy + 0.4f*u, 5.4f*u, 7.6f*u, -60, 240, 20, ei);
    Box(x, -1.1f, -8.1f, 1.1f, -0.1f, ei);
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

// анимация нажатия двигателя [1] и фар [2]
static double pressAt[3] = {0.0, 0.0, 0.0};
static const float PRESS_TIME = 0.35f;   // секунды

// 0 в момент нажатия, 1 когда анимация закончилась
static float PressT(int i)
{
    float t = (float)((Now() - pressAt[i]) / PRESS_TIME);
    return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
}

// вспышка ободка вокруг кнопки
static void Glow(float x, float y, float r, float pulse, const CRGBA& c)
{
    if (pulse <= 0.01f) return;
    CRGBA glow = c;
    glow.a = (uint8_t)(255 * pulse);
    Arc(x, y, r*0.90f, r*(1.0f + 0.08f*pulse), 0, 360, glow);
}

// ---------- анимация двигателя по образцу (вариант 2) ----------
// s: 0 = заглушен, 1 = заведён. Квадратики прилетают снизу и складываются в палочку,
// при выключении всё идёт в обратную сторону
struct Key { float x, y, a; };
static const float EF[12] = {33,35,38,40,42,43,45,47,49,51,54,59};
static const Key EK[4][12] = {
    {{-0.43f,0.72f,-25}, {-0.43f,0.62f,-22}, {-0.45f,0.57f,-20}, {-0.42f,0.43f,-15}, {-0.37f,0.25f,-5}, {-0.35f,0.15f,0}, {-0.31f,-0.12f,20}, {-0.25f,-0.25f,35}, {-0.17f,-0.34f,35}, {-0.08f,-0.38f,15}, {0.00f,-0.40f,0}, {0.00f,-0.40f,0}},
    {{-0.20f,0.70f,-30}, {-0.20f,0.60f,-25}, {-0.24f,0.46f,-20}, {-0.22f,0.32f,-10}, {-0.17f,0.20f,10}, {-0.15f,0.13f,20}, {-0.10f,-0.02f,40}, {-0.08f,-0.07f,30}, {-0.04f,-0.10f,15}, {-0.01f,-0.12f,5}, {0.00f,-0.11f,0}, {0.00f,-0.11f,0}},
    {{0.25f,0.68f,30}, {0.25f,0.57f,25}, {0.19f,0.43f,15}, {0.18f,0.32f,5}, {0.18f,0.21f,-15}, {0.17f,0.17f,-25}, {0.11f,0.07f,-35}, {0.04f,0.05f,-20}, {0.02f,0.04f,-10}, {0.01f,0.03f,-5}, {0.00f,0.03f,0}, {0.00f,0.03f,0}},
    {{0.43f,0.72f,25}, {0.43f,0.63f,22}, {0.39f,0.51f,18}, {0.39f,0.37f,10}, {0.40f,0.20f,0}, {0.39f,0.12f,-10}, {0.27f,-0.09f,-30}, {0.22f,-0.21f,-30}, {0.11f,-0.24f,-15}, {0.06f,-0.26f,-8}, {0.00f,-0.26f,0}, {0.00f,-0.26f,0}}
};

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

static void Square(float cx, float cy, float hw, float hh, float deg, const CRGBA& c)
{
    float a = deg * 0.0174533f, cs = cosf(a), sn = sinf(a);
    float ax = cs*hw, ay = sn*hw, bx = -sn*hh, by = cs*hh;
    Poly(cx - ax + bx, cy - ay + by,  cx + ax + bx, cy + ay + by,
         cx - ax - bx, cy - ay - by,  cx + ax - bx, cy + ay - by, c);
}

static void EngineIcon(float x, float y, float r, float s)
{
    const CRGBA off = {200, 12, 30, 255}, on = {255, 255, 255, 255}, blue = {130, 160, 176, 255};
    float frame = 33.0f + 26.0f * s;
    float warm = Clamp01((frame - 41.0f) / 17.0f);          // красный -> белый
    CRGBA ring = Mix(off, on, warm, 1.0f);
    Arc(x, y, r*0.27f, r*0.38f, -52, 232, ring);

    if (s >= 0.999f) { Rect(x - r*0.06f, y - r*0.40f, x + r*0.06f, y + r*0.04f, on); return; }
    if (s <= 0.001f) return;

    int k = 0;
    while (k < 10 && frame > EF[k+1]) ++k;
    float m = Clamp01((frame - EF[k]) / (EF[k+1] - EF[k]));
    float show = Clamp01((frame - 33.0f) / 7.0f);           // проявляются при вылете
    float dots = show * Clamp01((49.0f - frame) / 4.0f);    // кружки гаснут раньше
    float join = Clamp01((frame - 55.0f) / 3.0f);           // квадратики смыкаются
    float tint = Clamp01((frame - 40.0f) / 8.0f);           // голубой -> цвет кольца
    CRGBA sq = Mix(blue, ring, tint, show);
    CRGBA dot = blue;
    dot.a = (uint8_t)(255 * dots);

    for (int i = 0; i < 4; ++i)
    {
        const Key& p = EK[i][k];
        const Key& q = EK[i][k+1];
        float px = x + r * (p.x + (q.x - p.x) * m);
        float py = y + r * (p.y + (q.y - p.y) * m);
        Square(px, py, r*0.06f, r*(0.05f + 0.025f*join), p.a + (q.a - p.a) * m, sq);
        if (dot.a)
        {
            float side = i < 2 ? -0.07f : 0.07f;
            Arc(px + r*side, py - r*0.13f, r*0.02f, r*0.043f, 0, 360, dot);
        }
    }
}

// фара: on = включаем (волна 1 раз, лучи встают на место),
// иначе выключаем (волна 2 раза, остаётся только полукруг); t = 0..1
static void HeadIcon(float x, float y, float r, bool on, float t)
{
    const CRGBA yellow = {255, 210, 60, 255}, white = {255, 255, 255, 255};
    CRGBA c = on ? Mix(white, yellow, Clamp01(t*2), 1.0f) : Mix(yellow, white, Clamp01((t-0.5f)*2), 1.0f);
    Rect(x + r*0.09f, y - r*0.37f, x + r*0.23f, y + r*0.37f, c);
    Arc(x + r*0.22f, y, r*0.23f, r*0.37f, -90, 90, c);
    if (!on && t >= 1.0f) return;

    float cycles = on ? 1.0f : 2.0f;
    float u = on ? t : Clamp01(t / 0.8f);                       // время самой волны
    float keep = on ? Clamp01(0.35f + t*3.0f) : 1.0f - Clamp01((t - 0.8f) / 0.2f);   // длина лучей
    for (int i = -1; i <= 1; ++i)
    {
        float len = r * ((i == 0 ? 0.72f : 0.54f) - 0.05f) * keep;
        if (len < r*0.02f) continue;
        // лучи по очереди выстреливают вперёд и возвращаются
        float q = u * (cycles + 0.36f) - (i + 1) * 0.18f;
        float bump = (q > 0 && q < cycles) ? sinf((q - floorf(q)) * 3.14159f) : 0.0f;
        float shift = r*0.16f*bump, extra = r*0.06f*bump;
        float x1 = x - r*0.05f, yy = y + i*r*0.24f;
        Rect(x1 - len - shift - extra, yy - r*0.055f, x1 - shift, yy + r*0.055f, c);
    }
}

// значки на кнопках; все размеры в долях радиуса кнопки, сняты с образца
static void ButtonIcons(bool lights, bool engine)
{
    float r = btnR, y = btnY;
    // замок: пока открывается или закрывается, значок увеличивается, а ободок вспыхивает
    const CRGBA lc = LockColor();
    float x = btnX[0];
    float pulse = sinf(lockT * 3.14159f);                 // 0 в покое, 1 на середине
    if (pulse > 0.01f)
    {
        CRGBA glow = lc;
        glow.a = (uint8_t)(255 * pulse);
        Arc(x, y, r*0.90f, r*(1.0f + 0.08f*pulse), 0, 360, glow);
    }
    {
        float k = r * (1.0f + 0.30f*pulse);
        float up = k*0.17f * LockLift();
        Rect(x - k*0.29f, y - k*0.07f, x + k*0.29f, y + k*0.31f, lc);
        Arc(x, y - k*0.13f - up, k*0.115f, k*0.195f, 180, 360, lc);
        Rect(x - k*0.195f, y - k*0.13f - up, x - k*0.115f, y - k*0.06f, lc);
        Rect(x + k*0.115f, y - k*0.13f - up, x + k*0.195f, y - k*(0.06f + 0.18f * LockLift()), lc);
    }
    // двигатель: идём к нужному состоянию за 0.85 с
    {
        static float st = 1.0f;
        static double last = 0.0;
        double t = Now();
        float dt = (float)(t - last);
        last = t;
        float target = engine ? 1.0f : 0.0f;
        float step = fminf(dt, 0.05f) / 0.85f;
        if (dt > 0.3f) st = target;                 // только что сели: без анимации
        else if (st < target) st = fminf(st + step, target);
        else st = fmaxf(st - step, target);
        EngineIcon(btnX[1], y, r, st);
    }
    // фары: выключение 1 с, включение 0.6 с
    {
        static bool was = false;
        static double since = 0.0, last = 0.0;
        double t = Now();
        if (t - last > 0.3) { was = lights; since = 0.0; }        // только что сели: без анимации
        else if (lights != was) { was = lights; since = t; }
        last = t;
        HeadIcon(btnX[2], y, r, lights, Clamp01((float)((t - since) / (lights ? 0.6 : 1.0))));
    }
}

static void HudDraw_hook()
{
    HudDraw_orig();

    void* veh = MyVehicle();
    UpdateLock(veh);
    if (!veh) return;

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
    bool lights = ((AT(uint8_t, V_LIGHTS) >> 3) & 3) == 2;

    // запоминаем настройки графики, чтобы вернуть их другим модам
    void* oldTexture = nullptr;
    void* oldAlpha = nullptr;
    RenderStateGet(1, &oldTexture);
    RenderStateGet(12, &oldAlpha);
    RenderState(1, nullptr);      // без текстуры
    RenderState(12, (void*)1);    // прозрачность

    // круг: чёрная обводка, серое кольцо, красная зона
    float cx = w * 0.295f - h * 0.02f;    // ровно над средней кнопкой
    float cy = h * 0.71f, R = h * 0.08976f;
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
    // замок открывается и закрывается плавно, за 0.4 секунды
    static void* animCar = nullptr;
    static double animTime = 0.0;
    float goal = unlocked ? 1.0f : 0.0f;
    float step = fminf((float)(now - animTime), 0.05f) * 2.5f;
    animTime = now;
    if (veh != animCar) { animCar = veh; lockT = goal; }      // в новой машине без анимации
    else if (lockT < goal) lockT = fminf(goal, lockT + step);
    else                   lockT = fmaxf(goal, lockT - step);

    float iy = cy + R*1.36f;

    // машина и цифра оранжевые; после удара на время краснеют
    static const CRGBA ORANGE = {255,188,50,255};
    float health = AT(float, V_HEALTH);
    static void* hurtCar = nullptr;
    static float lastHealth = 0.0f;
    static double hurtUntil = 0.0;
    if (veh != hurtCar) { hurtCar = veh; hurtUntil = 0.0; }
    else if (health < lastHealth - 5.0f) hurtUntil = now + 1.2;
    lastHealth = health;
    const CRGBA& carColor = now < hurtUntil ? RED : ORANGE;
    float o = fmaxf(1.0f, R * 0.015f);
    for (int i = 0; i < 8; ++i)
        Icons(cx + OX[i]*o, iy + OY[i]*o, R, lights, engine, carColor, &BLACK);
    Icons(cx, iy, R, lights, engine, carColor, nullptr);
    // кнопки
    btnR = h * 0.050f;
    btnY = h * 0.91f;
    for (int i = 0; i < 3; ++i)
    {
        btnX[i] = w * 0.295f - h * 0.145f + i * btnR * 2.5f;   // в 1 мм от стрелок
        Arc(btnX[i], btnY, 0,          btnR*0.925f, 0, 360, GLASS);   // тёмный прозрачный круг
        Arc(btnX[i], btnY, btnR*0.925f, btnR,       0, 360, RIM);     // тонкая белая обводка
    }

    ButtonIcons(lights, engine);

    // текст
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", (int)kmh);
    Label(buf, cx, cy - R*0.085f, R*0.378f, R*0.085f, R*0.045f, WHITE);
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
    // удар: машину резко толкнуло или у неё убыла прочность, передача светится оранжевым
    static void* hitCar = nullptr;
    static float lastV[3], lastHp = 0.0f;
    static double hitTime = 0.0, hitUntil = 0.0;
    float hdt = fminf((float)(now - hitTime), 0.05f);
    float dx = v[0]-lastV[0], dy = v[1]-lastV[1], dz = v[2]-lastV[2];
    float jerk = sqrtf(dx*dx + dy*dy + dz*dz) * 180.0f;     // км/ч за один кадр
    if (veh != hitCar || now - hitTime > 0.3) { hitCar = veh; hitUntil = 0.0; }
    else if (health < lastHp - 0.5f || jerk > fmaxf(5.0f, 150.0f * hdt)) hitUntil = now + 0.8;
    lastV[0] = v[0]; lastV[1] = v[1]; lastV[2] = v[2];
    lastHp = health;
    hitTime = now;
    if (now < hitUntil) gearColor = {255, 150, 30, 255};

    Label(buf, cx, cy + R*0.60f, R*0.18f, R*0.042f, R*0.032f, gearColor);
    Label("KM/H", cx, cy + R*0.995f, R*0.15f, R*0.038f, R*0.028f, WHITE);
    int hp = (int)(health / 10.0f);
    if (hp < 0) hp = 0;
    if (hp > 100) hp = 100;
    snprintf(buf, sizeof(buf), "%d", hp);
    SmallNumber(buf, cx - R*0.654f, cy + R*1.436f, R, carColor);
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

static void Touch_hook(int type, int finger, int x, int y)
{
    Touch_orig(type, finger, x, y);
    // 2 = нажатие; в паузе и меню спидометр не рисуется, и кнопки молчат
    if (type != 2 || Now() - drawnAt > 0.5) return;
    if (x < btnX[0] - btnR * 1.15f) return;   // левее уже стрелки управления

    void* veh = MyVehicle();
    if (!veh) return;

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
            UpdateLock(veh);
        }
        else if (i == 1)
        {
            pressAt[1] = Now();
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
            pressAt[2] = Now();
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
    Log("load: старт v44", "w");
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
    CancelEngineSound = (decltype(CancelEngineSound))aml->GetSym(game, "_ZN21CAEVehicleAudioEntity24CancelVehicleEngineSoundEs");
    if (!CancelEngineSound ||
        !HookSlot(base + SLOT_PLAYER_ENGINE, (void*)PlayerEngine_hook, (void**)&PlayerEngine_orig) ||
        !HookSlot(base + SLOT_DUMMY_ENGINE, (void*)DummyEngine_hook, (void**)&DummyEngine_orig))
        Log("load: звук не подключен");
    Log("load: готово");
}
