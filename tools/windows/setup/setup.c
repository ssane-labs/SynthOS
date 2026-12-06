/* SynthOS Setup: the Windows app that puts SynthOS next to Windows (no USB stick, no firmware settings).
   One file: the system image, the boot files and the install scripts are appended to the program
   (mkwinsetup.py). The window is drawn by the program itself, the way SynthOS draws its own: the default
   wallpaper, the system's liquid glass, its controls and its animations, paced by the display's refresh
   (DwmFlush). The disk work is done by install.ps1 / uninstall.ps1, run hidden in their -Gui mode, which
   report progress as
   "@@" lines. */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <dwmapi.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

#define BASE_W 880
#define BASE_H 580
#define MARGIN 30
#define BG_W 1320
#define BG_H 870
#define WM_APP_FRAME (WM_APP + 1)
#define WM_APP_LINE (WM_APP + 2)
#define WM_APP_EXIT (WM_APP + 3)
#define WM_APP_UNPACKED (WM_APP + 4)
#define MAX_PLACES 6

/* ---------- strings ---------- */

enum {
    S_TITLE,
    S_SUB,
    S_F1,
    S_F2,
    S_F3,
    S_START,
    S_CHECKING,
    S_REMOVE,
    S_INSTALLED,
    S_STEP1,
    S_STEP2,
    S_STEP3,
    S_STEP4,
    S_PLACE_H,
    S_PLACE_SUB,
    S_DRIVE,
    S_FREEDISK,
    S_SYSTEM,
    S_INFO,
    S_SIZE,
    S_GB,
    S_USED,
    S_FREE,
    S_BACK,
    S_NEXT,
    S_REVIEW_H,
    S_R_WHERE,
    S_R_SIZE,
    S_R_START,
    S_R_START_V,
    S_R_WIN,
    S_R_WIN_V,
    S_R_WIN_FREE,
    S_SECURE,
    S_NOSHIM,
    S_BITLOCKER,
    S_INSTALL,
    S_ING_H,
    S_ING_SUB,
    S_ST_SPACE,
    S_ST_COPY,
    S_ST_EFI,
    S_ST_BOOT,
    S_DONE_H,
    S_DONE_SUB,
    S_RESTART,
    S_LATER,
    S_ERR_H,
    S_CLOSE,
    S_NOSPACE,
    S_RM_H,
    S_RM_SUB,
    S_RM_GO,
    S_CANCEL,
    S_RMING_H,
    S_RM_BOOT,
    S_RM_EFI,
    S_RM_SPACE,
    S_RMD_H,
    S_RMD_SUB,
    S_BUSY,
    S_ERR_GENERIC,
    S_COUNT
};

static const wchar_t *const ru[S_COUNT] = {
    L"Установка SynthOS",
    L"Новая система рядом с Windows. Без флешки и без настроек BIOS — Windows и ваши файлы остаются на "
    L"месте.",
    L"Windows остаётся",
    L"Выбор системы при включении",
    L"Удаление в один клик",
    L"Начать",
    L"Проверяю компьютер…",
    L"Удалить SynthOS",
    L"SynthOS уже установлен на этом компьютере.",
    L"Начало",
    L"Место",
    L"Проверка",
    L"Установка",
    L"Где разместить SynthOS",
    L"Выбранный диск уменьшится на размер SynthOS. Файлы на нём не трогаются.",
    L"Диск %c:",
    L"Свободное место на диске %d",
    L"системный",
    L"%s  ·  %.0f ГБ  ·  свободно %.0f ГБ",
    L"Размер SynthOS",
    L"ГБ",
    L"Занято",
    L"Свободно",
    L"Назад",
    L"Далее",
    L"Всё готово к установке",
    L"Место",
    L"Размер",
    L"Запуск",
    L"меню SynthOS / Windows при включении, 3 секунды",
    L"Windows",
    L"диск %c: станет меньше на %d ГБ, файлы не меняются",
    L"не меняется, занимается свободное место",
    L"Secure Boot включён — выключать не нужно. При первом запуске один раз появится синее окно MokManager: "
    L"OK → любая клавиша → Enroll key from disk → SYNTHOS → synthos-key.cer → Continue → Yes → Reboot.",
    L"Secure Boot включён, а в этой сборке нет shim: выключите Secure Boot в настройках UEFI или добавьте "
    L"ключ "
    L"SYNTHOS\\synthos-key.cer в базу прошивки.",
    L"BitLocker будет приостановлен на две перезагрузки и включится сам.",
    L"Установить",
    L"Установка SynthOS",
    L"Не выключайте компьютер — это займёт пару минут.",
    L"Место на диске",
    L"Копирование системы",
    L"Загрузчик",
    L"Меню загрузки",
    L"SynthOS установлен",
    L"После перезагрузки откроется SynthOS. При каждом включении будет меню: SynthOS или Windows.",
    L"Перезагрузить",
    L"Позже",
    L"Не получилось",
    L"Закрыть",
    L"Нигде нет %d ГБ свободного места: освободите место на любом диске и запустите установку снова.",
    L"Удалить SynthOS?",
    L"Раздел SynthOS со всеми файлами будет стёрт, загрузчик и пункт меню удалены, а место вернётся Windows.",
    L"Удалить",
    L"Отмена",
    L"Удаление SynthOS",
    L"Меню загрузки",
    L"Файлы загрузчика",
    L"Раздел и место на диске",
    L"SynthOS удалён",
    L"Место вернулось Windows. Компьютер снова запускается сразу в Windows.",
    L"Идёт работа с диском — дождитесь окончания.",
    L"Сценарий установки завершился с ошибкой.",
};

static const wchar_t *const en[S_COUNT] = {
    L"SynthOS Setup",
    L"A new system next to Windows. No USB stick and no BIOS settings — Windows and your files stay where "
    L"they are.",
    L"Windows stays",
    L"Pick a system at power-on",
    L"Removed in one click",
    L"Get started",
    L"Checking this PC…",
    L"Remove SynthOS",
    L"SynthOS is already installed on this PC.",
    L"Welcome",
    L"Location",
    L"Review",
    L"Install",
    L"Where should SynthOS go?",
    L"The chosen drive gives up this much space for SynthOS. Its files are not touched.",
    L"Drive %c:",
    L"Free space on disk %d",
    L"system",
    L"%s  ·  %.0f GB  ·  %.0f GB free",
    L"Size for SynthOS",
    L"GB",
    L"Used",
    L"Free",
    L"Back",
    L"Continue",
    L"Ready to install",
    L"Location",
    L"Size",
    L"Startup",
    L"a SynthOS / Windows menu at power-on, 3 seconds",
    L"Windows",
    L"drive %c: gets %d GB smaller, its files are not changed",
    L"not changed, free space is used",
    L"Secure Boot is on — leave it on. At the first start a blue MokManager screen appears once: "
    L"OK → any key → Enroll key from disk → SYNTHOS → synthos-key.cer → Continue → Yes → Reboot.",
    L"Secure Boot is on and this build has no shim: turn Secure Boot off in the UEFI settings or add "
    L"SYNTHOS\\synthos-key.cer to the firmware's keys.",
    L"BitLocker is suspended for two restarts and turns itself back on.",
    L"Install",
    L"Installing SynthOS",
    L"Keep the PC on — this takes a couple of minutes.",
    L"Space on the disk",
    L"Copying the system",
    L"Boot loader",
    L"Boot menu",
    L"SynthOS is installed",
    L"SynthOS opens after a restart. Every time the PC starts there is a menu: SynthOS or Windows.",
    L"Restart now",
    L"Later",
    L"Something went wrong",
    L"Close",
    L"No drive has %d GB to spare: free up space on any drive and run Setup again.",
    L"Remove SynthOS?",
    L"The SynthOS partition and all files in it are erased, its boot entry goes, and the space returns to "
    L"Windows.",
    L"Remove",
    L"Cancel",
    L"Removing SynthOS",
    L"Boot menu",
    L"Boot files",
    L"Partition and disk space",
    L"SynthOS was removed",
    L"The space is back with Windows, and the PC starts straight into Windows again.",
    L"The disk is being changed — wait until it is done.",
    L"The setup script ended with an error.",
};

static const wchar_t *const *T = en;

/* ---------- state ---------- */

enum { P_WELCOME, P_PLACE, P_REVIEW, P_INSTALL, P_DONE, P_ERROR, P_REMOVE, P_REMOVING, P_REMOVED, P_COUNT };
enum {
    ID_NONE,
    ID_CLOSE,
    ID_MIN,
    ID_PRIMARY,
    ID_SECONDARY,
    ID_SLIDER,
    ID_PLACE0,
    ID_MAX = ID_PLACE0 + MAX_PLACES
};

struct place {
    wchar_t key[16], letter, label[64], disk_name[96];
    int disk, max;
    double disk_gb, total_gb, free_gb;
    BOOL system;
};

static struct {
    HWND hwnd;
    float s;                    /* device pixels per logical pixel */
    int fw, fh, ox, oy, cw, ch; /* frame size, content origin and size (device) */
    uint32_t *px;               /* frame, premultiplied BGRA */
    uint32_t *base;             /* wallpaper, card and shadows: the part that does not move */
    HDC mdc, tdc, adc;
    HBITMAP mbmp, tbmp, abmp;
    uint32_t *apx;             /* the frame scaled, while the window opens or closes */
    uint32_t *tpx;             /* text mask */
    uint8_t *wall;             /* BG_W x BG_H RGB from the payload, or NULL */
    uint32_t *sharp;           /* scaled to the content size */
    wchar_t dir[MAX_PATH];     /* where the scripts and the image are */
    HANDLE wake;
    volatile LONG frame_pending;
    BOOL animating;
    double now, last;

    int page, prev_page, dir_sign;
    double page_t0;
    double slide, slide_v; /* the page slide's spring, 1024 = a quarter of the card away */
    double open_t0, close_t0;
    BOOL closing;
    double shake_t0;

    /* probe */
    int probe; /* 0 running, 1 done, 2 failed */
    BOOL unpacked;
    int min_gb;
    BOOL secure, shim, bitlocker, installed;
    struct place places[MAX_PLACES];
    int nplaces, sel, size_gb;
    wchar_t error[1024];

    /* install / remove */
    BOOL busy;
    int step; /* index of the running step */
    int steps_done;
    double pct, pct_shown;
    BOOL saw_fail;
    double done_t0;

    /* input */
    int hot, pressed;
    BOOL dragging;
    float hover[ID_MAX];
    float sel_y; /* the selection highlight, sliding between places */
    float size_shown;
    struct {
        int id;
        float x0, y0, x1, y1;
    } hits[24];
    int nhits;
} g;

/* ---------- time and easing ---------- */

static double now_s(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

static float clampf(float v, float a, float b)
{
    return v < a ? a : v > b ? b : v;
}

static float ease_out(float t)
{
    t = clampf(t, 0, 1);
    float u = 1 - t;
    return 1 - u * u * u;
}

/* the system's spring (anim.c): a critically damped motion sampled over the animation, never passing the end
 */
static float ease_spring(float t)
{
    static const uint16_t curve[65] = {
        0,    7,    27,   56,   92,   133,  178,  224,  271,  318,  364,  409,  453,  495,  535,  573,  608,
        642,  673,  703,  730,  755,  779,  800,  820,  839,  855,  871,  885,  898,  910,  921,  931,  940,
        948,  955,  962,  968,  974,  979,  983,  988,  991,  995,  998,  1001, 1003, 1005, 1008, 1009, 1011,
        1013, 1014, 1015, 1017, 1018, 1019, 1019, 1020, 1021, 1022, 1022, 1023, 1023, 1024,
    };
    float f = clampf(t, 0, 1) * 64;
    int i = (int)f;
    if (i >= 64)
        return 1;
    return (curve[i] + (curve[i + 1] - curve[i]) * (f - i)) / 1024;
}

static float ease_in_out(float t)
{
    t = clampf(t, 0, 1);
    if (t < 0.5f)
        return 4 * t * t * t;
    float u = 1 - t;
    return 1 - 4 * u * u * u;
}

static float smooth(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0, 1);
    return t * t * (3 - 2 * t);
}

/* moves v toward target at a rate independent of the frame rate; reports whether it is still moving */
static BOOL approach(float *v, float target, float rate)
{
    float dt = (float)(g.now - g.last);
    if (dt > 0.1f)
        dt = 0.1f;
    *v += (target - *v) * (1 - expf(-rate * dt));
    if (fabsf(*v - target) < 0.002f) {
        *v = target;
        return FALSE;
    }
    g.animating = TRUE;
    return TRUE;
}

/* ---------- pixels ---------- */

static float g_dx, g_alpha = 1;                /* page offset (logical) and opacity */
static int clip_x0, clip_y0, clip_x1, clip_y1; /* device */

static void clip_all(void)
{
    clip_x0 = 0, clip_y0 = 0, clip_x1 = g.fw, clip_y1 = g.fh;
}

static float LX(float v)
{
    return g.ox + (v + g_dx) * g.s;
}

static float LY(float v)
{
    return g.oy + v * g.s;
}

static inline void blend(uint32_t *d, uint32_t rgb, float a)
{
    if (a <= 0.002f)
        return;
    if (a > 1)
        a = 1;
    uint32_t ia = (uint32_t)(a * 256), na = 256 - ia, v = *d;
    uint32_t b = ((v & 0xff) * na + (rgb & 0xff) * ia) >> 8;
    uint32_t gg = (((v >> 8) & 0xff) * na + ((rgb >> 8) & 0xff) * ia) >> 8;
    uint32_t r = (((v >> 16) & 0xff) * na + ((rgb >> 16) & 0xff) * ia) >> 8;
    uint32_t al = (((v >> 24) & 0xff) * na + 255 * ia) >> 8;
    *d = b | gg << 8 | r << 16 | al << 24;
}

static float sd_rrect(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float in = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

enum { FILL, STROKE, SHADOW };

/* a rounded rectangle in device pixels: filled, a stroke inside the edge (r2 wide) or a soft shadow (r2 =
 * blur) */
static void shape(uint32_t *dst, float x, float y, float w, float h, float r, int mode, uint32_t c1, float a,
                  float r2)
{
    if (w <= 0 || h <= 0 || a <= 0.002f)
        return;
    float grow = mode == SHADOW ? r2 * 2 : 1;
    int x0 = (int)floorf(x - grow), y0 = (int)floorf(y - grow), x1 = (int)ceilf(x + w + grow),
        y1 = (int)ceilf(y + h + grow);
    if (x0 < clip_x0)
        x0 = clip_x0;
    if (y0 < clip_y0)
        y0 = clip_y0;
    if (x1 > clip_x1)
        x1 = clip_x1;
    if (y1 > clip_y1)
        y1 = clip_y1;
    float cx = x + w / 2, cy = y + h / 2, hw = w / 2, hh = h / 2;
    if (r > hw)
        r = hw;
    if (r > hh)
        r = hh;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = dst + (size_t)py * g.fw;
        for (int px = x0; px < x1; px++) {
            float d = sd_rrect(px + 0.5f, py + 0.5f, cx, cy, hw, hh, r), cov;
            switch (mode) {
            case STROKE:
                cov = clampf(r2 / 2 + 0.5f - fabsf(d + r2 / 2), 0, 1);
                break;
            case SHADOW:
                cov = 1 - smooth(-r2, r2, d);
                break;
            default:
                cov = clampf(0.5f - d, 0, 1);
                break;
            }
            if (cov > 0)
                blend(row + px, c1, cov * a);
        }
    }
}

/* logical-coordinate versions for page content */
static void rrect(float x, float y, float w, float h, float r, uint32_t c, float a)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, FILL, c, a * g_alpha, 0);
}

static void rstroke(float x, float y, float w, float h, float r, uint32_t c, float a, float lw)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, STROKE, c, a * g_alpha, lw * g.s);
}

static void rshadow(float x, float y, float w, float h, float r, uint32_t c, float a, float blur)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, SHADOW, c, a * g_alpha, blur * g.s);
}

static void circle(float cx, float cy, float rad, uint32_t c, float a)
{
    rrect(cx - rad, cy - rad, rad * 2, rad * 2, rad, c, a);
}

/* a line with round caps */
static void line(float ax, float ay, float bx, float by, float lw, uint32_t c, float a)
{
    ax = LX(ax), ay = LY(ay), bx = LX(bx), by = LY(by), lw *= g.s;
    a *= g_alpha;
    int x0 = (int)floorf(fminf(ax, bx) - lw), x1 = (int)ceilf(fmaxf(ax, bx) + lw);
    int y0 = (int)floorf(fminf(ay, by) - lw), y1 = (int)ceilf(fmaxf(ay, by) + lw);
    x0 = x0 < clip_x0 ? clip_x0 : x0, y0 = y0 < clip_y0 ? clip_y0 : y0;
    x1 = x1 > clip_x1 ? clip_x1 : x1, y1 = y1 > clip_y1 ? clip_y1 : y1;
    float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            float qx = px + 0.5f - ax, qy = py + 0.5f - ay;
            float t = len2 > 0 ? clampf((qx * dx + qy * dy) / len2, 0, 1) : 0;
            float ex = qx - dx * t, ey = qy - dy * t;
            float cov = clampf(lw / 2 + 0.5f - sqrtf(ex * ex + ey * ey), 0, 1);
            if (cov > 0)
                blend(g.px + (size_t)py * g.fw + px, c, cov * a);
        }
}

/* an arc of a ring from angle a0 over span (radians, clockwise from the top), its tail fading out */
static void arc(float cx, float cy, float rad, float lw, float a0, float span, uint32_t c, float a)
{
    cx = LX(cx), cy = LY(cy), rad *= g.s, lw *= g.s;
    a *= g_alpha;
    int x0 = (int)(cx - rad - lw), x1 = (int)(cx + rad + lw + 1), y0 = (int)(cy - rad - lw),
        y1 = (int)(cy + rad + lw + 1);
    x0 = x0 < clip_x0 ? clip_x0 : x0, y0 = y0 < clip_y0 ? clip_y0 : y0;
    x1 = x1 > clip_x1 ? clip_x1 : x1, y1 = y1 > clip_y1 ? clip_y1 : y1;
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            float qx = px + 0.5f - cx, qy = py + 0.5f - cy, d = sqrtf(qx * qx + qy * qy);
            float cov = clampf(lw / 2 + 0.5f - fabsf(d - rad), 0, 1);
            if (cov <= 0)
                continue;
            float ang = atan2f(qx, -qy) - a0;
            ang = fmodf(ang, 6.2831853f);
            if (ang < 0)
                ang += 6.2831853f;
            if (ang > span)
                continue;
            blend(g.px + (size_t)py * g.fw + px, c, cov * a * (0.15f + 0.85f * ang / span));
        }
}

/* ---------- the system's liquid glass ----------

   The same material SynthOS draws its panels and controls with (kernel/gui/glass.c, the default "Mist" look):
   what lies under the glass is shrunk and frosted; along the edge a band bends a sharper copy of it like a
   lens, a little apart per colour, and catches light from the top left. The numbers are the system's, in
   device pixels. */

#define LENS_SCALE 2

/* the colours of the default (Mist) look: dark text on light glass, the blue accent */
#define C_TEXT 0x2c3039
#define C_SECOND 0x767a87
#define C_ACCENT 0x007aff
#define C_GREEN 0x34c759
#define C_RED 0xff3b30
#define C_ORANGE 0xff9500
#define TINT_MIST 0x788caa /* the Mist look's tint, RGB(120, 140, 170) */

static const uint8_t refract_lut[64] = {
    233, 255, 249, 236, 222, 207, 193, 179, 166, 155, 143, 133, 123, 114, 106, 98, 91, 84, 78, 72, 67, 62,
    57,  53,  48,  45,  41,  37,  34,  31,  29,  26,  24,  21,  19,  17,  15,  14, 12, 11, 10, 8,  7,  6,
    5,   5,   4,   3,   3,   2,   2,   1,   1,   1,   1,   0,   0,   0,   0,   0,  0,  0,  0,  0};
static const uint8_t rim_lut[64] = {253, 243, 230, 213, 195, 175, 155, 136, 118, 101, 85, 72, 60, 49, 41, 33,
                                    27,  22,  17,  14,  11,  9,   7,   5,   4,   3,   3,  2,  2,  1,  1,  1};

struct look {
    uint32_t tint; /* its alpha in the top byte */
    int scale, blur, saturation, band, refract, rim, brightness, outline;
    BOOL dispersion;
};

/* a toward b by t/255 (RGB) */
static uint32_t cmix(uint32_t a, uint32_t b, int t)
{
    t = t < 0 ? 0 : t > 255 ? 255 : t;
    uint32_t r = (((a >> 16) & 255) * (uint32_t)(255 - t) + ((b >> 16) & 255) * (uint32_t)t) / 255;
    uint32_t gg = (((a >> 8) & 255) * (uint32_t)(255 - t) + ((b >> 8) & 255) * (uint32_t)t) / 255;
    uint32_t bb = ((a & 255) * (uint32_t)(255 - t) + (b & 255) * (uint32_t)t) / 255;
    return r << 16 | gg << 8 | bb;
}

static uint32_t with_alpha(uint32_t c, int a)
{
    return (c & 0xffffff) | (uint32_t)(a < 0 ? 0 : a > 255 ? 255 : a) << 24;
}

/* GLASS_PANEL of the light liquid look: the card everything sits on */
static struct look look_panel(void)
{
    struct look l = {with_alpha(cmix(0xfafafc, TINT_MIST, 34), 78), 8, 3, 330, 30, 32, 30, 16, 0, TRUE};
    return l;
}

/* GLASS_CONTROL: buttons, radios, the slider; tint colours it (the accent of a primary button), lift
 * brightens */
static struct look look_control(uint32_t tint, int lift)
{
    struct look l = {
        with_alpha(cmix(0xffffff, TINT_MIST, 18), 120), 2, 1, 330, 10, 9, 170, 10 + lift, 34, TRUE};
    if (tint) {
        int a = (int)(l.tint >> 24);
        l.tint = with_alpha(cmix(l.tint, tint, 210), a > 200 ? a : 200);
    }
    return l;
}

struct capture {
    uint32_t *small, *sharp;
    int sw, sh, hw, hh; /* their sizes */
    int sx, sy;         /* where they start (device) */
    int scale, luma;
};

static void box_pass(uint32_t *px, int w, int h, int horizontal, int radius, uint32_t *tmp)
{
    int lines = horizontal ? h : w, len = horizontal ? w : h, window = radius * 2 + 1;
    unsigned inv = 65536u / (unsigned)window;
    for (int l = 0; l < lines; l++) {
        uint32_t *base = horizontal ? px + (size_t)l * w : px + l;
        int step = horizontal ? 1 : w;
        unsigned r = 0, gg = 0, b = 0;
        for (int i = -radius; i <= radius; i++) {
            uint32_t p = base[(i < 0 ? 0 : i > len - 1 ? len - 1 : i) * step];
            r += p >> 16 & 0xff, gg += p >> 8 & 0xff, b += p & 0xff;
        }
        for (int i = 0; i < len; i++) {
            tmp[i] = (r * inv >> 16) << 16 | (gg * inv >> 16) << 8 | (b * inv >> 16);
            int o = i - radius, n = i + radius + 1;
            uint32_t out = base[(o < 0 ? 0 : o) * step], in = base[(n > len - 1 ? len - 1 : n) * step];
            r += (in >> 16 & 0xff) - (out >> 16 & 0xff);
            gg += (in >> 8 & 0xff) - (out >> 8 & 0xff);
            b += (in & 0xff) - (out & 0xff);
        }
        for (int i = 0; i < len; i++)
            base[i * step] = tmp[i];
    }
}

static void blur_buf(uint32_t *px, int w, int h, int radius, int passes)
{
    uint32_t *tmp = malloc((size_t)(w > h ? w : h) * 4);
    if (!tmp)
        return;
    for (int p = 0; p < passes; p++)
        box_pass(px, w, h, 1, radius, tmp), box_pass(px, w, h, 0, radius, tmp);
    free(tmp);
}

/* averages scale x scale blocks of a w x h picture (stride words a row) from (x, y) into out */
static void shrink(const uint32_t *from, int stride, int x, int y, int w, int h, int scale, uint32_t *out,
                   int ow, int oh)
{
    for (int oy = 0; oy < oh; oy++)
        for (int ox = 0; ox < ow; ox++) {
            unsigned r = 0, gg = 0, b = 0, n = 0;
            int x0 = x + ox * scale, y0 = y + oy * scale;
            int x1 = x0 + scale < x + w ? x0 + scale : x + w, y1 = y0 + scale < y + h ? y0 + scale : y + h;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    uint32_t p = from[(size_t)yy * stride + xx];
                    r += p >> 16 & 0xff, gg += p >> 8 & 0xff, b += p & 0xff, n++;
                }
            n = n ? n : 1;
            out[(size_t)oy * ow + ox] = (r / n) << 16 | (gg / n) << 8 | (b / n);
        }
}

/* what lies under (x, y, w, h) and m pixels around, within the window's content: shrunk and frosted, and a
   sharp half-size copy for the lens */
static BOOL capture(struct capture *c, int x, int y, int w, int h, int m, int scale, int blur)
{
    memset(c, 0, sizeof(*c));
    int x0 = x - m, y0 = y - m, x1 = x + w + m, y1 = y + h + m;
    x0 = x0 < g.ox ? g.ox : x0, y0 = y0 < g.oy ? g.oy : y0;
    x1 = x1 > g.ox + g.cw ? g.ox + g.cw : x1, y1 = y1 > g.oy + g.ch ? g.oy + g.ch : y1;
    if (x1 - x0 < 2 || y1 - y0 < 2)
        return FALSE;
    c->sx = x0, c->sy = y0, c->scale = scale;
    c->hw = (x1 - x0 + LENS_SCALE - 1) / LENS_SCALE, c->hh = (y1 - y0 + LENS_SCALE - 1) / LENS_SCALE;
    c->sw = (x1 - x0 + scale - 1) / scale, c->sh = (y1 - y0 + scale - 1) / scale;
    c->sharp = malloc((size_t)c->hw * c->hh * 4);
    c->small = malloc((size_t)c->sw * c->sh * 4);
    if (!c->sharp || !c->small) {
        free(c->sharp), free(c->small);
        return FALSE;
    }
    shrink(g.px, g.fw, x0, y0, x1 - x0, y1 - y0, LENS_SCALE, c->sharp, c->hw, c->hh);
    shrink(c->sharp, c->hw, 0, 0, c->hw, c->hh, scale / LENS_SCALE, c->small, c->sw, c->sh);
    blur_buf(c->sharp, c->hw, c->hh, 1, 1);
    if (blur > 0)
        blur_buf(c->small, c->sw, c->sh, blur, 2);
    unsigned sum = 0, count = 0;
    for (int i = 0; i < c->sw * c->sh; i += 3, count++) {
        uint32_t p = c->small[i];
        sum += ((p >> 16 & 0xff) * 77 + (p >> 8 & 0xff) * 151 + (p & 0xff) * 28) >> 8;
    }
    c->luma = count ? (int)(sum / count) : 128;
    return TRUE;
}

/* the picture at (fx, fy) in 1/256 device pixels, from a copy `scale` times smaller */
static uint32_t sample_from(const uint32_t *px, int w, int h, int sx, int sy, int scale, int fx, int fy)
{
    fx = (fx - sx * 256) / scale - 128;
    fy = (fy - sy * 256) / scale - 128;
    fx = fx < 0 ? 0 : fx > (w - 1) * 256 ? (w - 1) * 256 : fx;
    fy = fy < 0 ? 0 : fy > (h - 1) * 256 ? (h - 1) * 256 : fy;
    int x0 = fx >> 8, y0 = fy >> 8, tx = fx & 255, ty = fy & 255;
    int x1 = x0 + 1 < w ? x0 + 1 : w - 1, y1 = y0 + 1 < h ? y0 + 1 : h - 1;
    uint32_t a = px[y0 * w + x0], b = px[y0 * w + x1], c = px[y1 * w + x0], d = px[y1 * w + x1];
    uint32_t wa = (uint32_t)((256 - tx) * (256 - ty)) >> 8, wb = (uint32_t)(tx * (256 - ty)) >> 8,
             wc = (uint32_t)((256 - tx) * ty) >> 8, wd = (uint32_t)(tx * ty) >> 8;
    uint32_t rb =
        ((a & 0xff00ffu) * wa + (b & 0xff00ffu) * wb + (c & 0xff00ffu) * wc + (d & 0xff00ffu) * wd) >> 8;
    uint32_t gch = ((a & 0xff00u) * wa + (b & 0xff00u) * wb + (c & 0xff00u) * wc + (d & 0xff00u) * wd) >> 8;
    return (rb & 0xff00ffu) | (gch & 0xff00u);
}

static uint32_t isqrt32(uint32_t v)
{
    uint32_t r = 0, bit = 1u << 30;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit)
            v -= r + bit, r = (r >> 1) + bit;
        else
            r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* distance from the edge of a rounded rectangle in 1/16 px (negative outside) and the outward normal in 1/256
 */
static int edge(int fx, int fy, int fw, int fh, int radius, int x, int y, int *nx, int *ny)
{
    int px = x * 16 + 8, py = y * 16 + 8;
    int l = fx * 16, t = fy * 16, r = (fx + fw) * 16, b = (fy + fh) * 16, rad = radius * 16;
    int cx = px < l + rad ? l + rad : px > r - rad ? r - rad : px;
    int cy = py < t + rad ? t + rad : py > b - rad ? b - rad : py;
    if (cx != px && cy != py) {
        int vx = px - cx, vy = py - cy;
        int len = (int)isqrt32((uint32_t)(vx * vx + vy * vy));
        if (!len) {
            *nx = *ny = 0;
            return rad;
        }
        *nx = vx * 256 / len, *ny = vy * 256 / len;
        return rad - len;
    }
    int dl = px - l, dr = r - px, dt = py - t, db = b - py;
    int d = dl < dr ? dl : dr;
    d = d < dt ? d : dt;
    d = d < db ? d : db;
    *nx = d == dl ? -256 : d == dr ? 256 : 0;
    *ny = *nx ? 0 : d == dt ? -256 : 256;
    return d;
}

static inline int clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* A pane of the glass at (x, y, w, h) device pixels with corner radius r, drawn into dst over what is there
   (render_rows of glass.c), at opacity a. */
static void glass_dev(uint32_t *dst, int fx, int fy, int fw, int fh, int radius, struct look l, float a)
{
    if (fw < 4 || fh < 4 || a <= 0.01f)
        return;
    int k = (int)lroundf(g.s) < 1 ? 1 : (int)lroundf(g.s);
    int scale = l.scale * k, band = (int)lroundf(l.band * g.s), refract = (int)lroundf(l.refract * g.s * 256);
    struct capture c;
    if (!capture(&c, fx, fy, fw, fh, (int)(6 * g.s), scale, l.blur)) {
        shape(dst, (float)fx, (float)fy, (float)fw, (float)fh, (float)radius, FILL, l.tint, a, 0);
        return;
    }
    if (radius > fw / 2)
        radius = fw / 2;
    if (radius > fh / 2)
        radius = fh / 2;
    int m = fw < fh ? fw : fh;
    band = band < m / 2 ? band : m / 2;
    int band16 = (band > 1 ? band : 1) * 16, inner = band + radius;
    int tint_a = (int)(l.tint >> 24), sat = l.saturation, lift = l.brightness;
    if (tint_a && c.luma < 150)
        lift += (150 - c.luma) * 3 / 4;
    int x0 = fx < clip_x0 ? clip_x0 : fx, y0 = fy < clip_y0 ? clip_y0 : fy;
    int x1 = fx + fw > clip_x1 ? clip_x1 : fx + fw, y1 = fy + fh > clip_y1 ? clip_y1 : fy + fh;
    int ia = (int)(clampf(a, 0, 1) * 256);
    for (int y = y0; y < y1; y++) {
        uint32_t *row = dst + (size_t)y * g.fw;
        BOOL edge_row = y < fy + inner || y >= fy + fh - inner;
        for (int x = x0; x < x1; x++) {
            int cov = 256, d = band16, nx = 0, ny = 0;
            if (edge_row || x < fx + inner || x >= fx + fw - inner) {
                d = edge(fx, fy, fw, fh, radius, x, y, &nx, &ny);
                if (d <= -8)
                    continue;
                if (d < 8)
                    cov = (d + 8) * 16;
            }
            uint32_t p;
            int spec = 0, ta = tint_a, shade = 0, sx = x * 256 + 128, sy = y * 256 + 128;
            if (band && d < band16) {
                int i = (d > 0 ? d : 0) * 64 / band16;
                ta = ta * (112 + i * 2) >> 8;
                int kk = refract * refract_lut[i] / 255;
                int dx = nx * kk >> 8, dy = ny * kk >> 8;
                if (l.dispersion) {
                    uint32_t pr = sample_from(c.sharp, c.hw, c.hh, c.sx, c.sy, LENS_SCALE, sx + dx * 9 / 8,
                                              sy + dy * 9 / 8);
                    uint32_t pg = sample_from(c.sharp, c.hw, c.hh, c.sx, c.sy, LENS_SCALE, sx + dx, sy + dy);
                    uint32_t pb = sample_from(c.sharp, c.hw, c.hh, c.sx, c.sy, LENS_SCALE, sx + dx * 7 / 8,
                                              sy + dy * 7 / 8);
                    p = (pr & 0xff0000u) | (pg & 0xff00u) | (pb & 0xffu);
                } else {
                    p = sample_from(c.sharp, c.hw, c.hh, c.sx, c.sy, LENS_SCALE, sx + dx, sy + dy);
                }
                p = cmix(sample_from(c.small, c.sw, c.sh, c.sx, c.sy, scale, sx, sy), p, 255 - i * 4);
                int light = (-nx * 181 - ny * 181) >> 8;
                int dir = light > 0 ? light * light >> 8 : (light * light >> 8) * 5 / 8;
                spec = rim_lut[i] * (l.rim * (64 + dir * 3 / 4) >> 8) >> 8;
                shade = refract_lut[i] * 26 >> 8;
            } else {
                p = sample_from(c.small, c.sw, c.sh, c.sx, c.sy, scale, sx, sy);
            }
            int r = (int)(p >> 16 & 0xff), gg = (int)(p >> 8 & 0xff), b = (int)(p & 0xff);
            int luma = (r * 77 + gg * 151 + b * 28) >> 8;
            r = clamp8(luma + ((r - luma) * sat >> 8) + lift - shade);
            gg = clamp8(luma + ((gg - luma) * sat >> 8) + lift - shade);
            b = clamp8(luma + ((b - luma) * sat >> 8) + lift - shade);
            uint32_t out = (uint32_t)r << 16 | (uint32_t)gg << 8 | (uint32_t)b;
            if (ta)
                out = cmix(out, l.tint, ta);
            if (spec > 0) {
                spec = spec > 255 ? 255 : spec;
                r = (int)(out >> 16 & 0xff), gg = (int)(out >> 8 & 0xff), b = (int)(out & 0xff);
                r += (255 - r) * spec >> 8, gg += (255 - gg) * spec >> 8, b += (255 - b) * spec >> 8;
                out = (uint32_t)r << 16 | (uint32_t)gg << 8 | (uint32_t)b;
            }
            int cv = (cov >= 256 ? 256 : cov) * ia >> 8;
            if (cv >= 256 && (row[x] >> 24) == 255)
                row[x] = out | 0xff000000u;
            else
                blend(row + x, out, cv / 256.0f);
        }
    }
    free(c.sharp), free(c.small);
    if (l.outline)
        shape(dst, fx - 1.0f, fy - 1.0f, fw + 2.0f, fh + 2.0f, radius + 1.0f, STROKE, 0,
              l.outline / 255.0f * a, 1);
}

/* the same in logical coordinates for page content: it moves and fades with the page */
static void glass(float x, float y, float w, float h, float r, struct look l)
{
    int x0 = (int)lroundf(LX(x)), y0 = (int)lroundf(LY(y));
    glass_dev(g.px, x0, y0, (int)lroundf(LX(x + w)) - x0, (int)lroundf(LY(y + h)) - y0, (int)lroundf(r * g.s),
              l, g_alpha);
}

/* ---------- text ---------- */

static wchar_t face[64] = L"Segoe UI", display[64] = L"Segoe UI";
static struct {
    int px, weight;
    BOOL display;
    HFONT font;
} fonts[16];
static int nfonts;

static int CALLBACK font_found(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM p)
{
    (void)lf, (void)tm, (void)type;
    *(BOOL *)p = TRUE;
    return 0;
}

static BOOL face_exists(const wchar_t *name)
{
    LOGFONTW lf = {0};
    BOOL found = FALSE;
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy(lf.lfFaceName, name);
    HDC dc = GetDC(NULL);
    EnumFontFamiliesExW(dc, &lf, font_found, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}

static void pick_face(void)
{
    if (face_exists(L"Segoe UI Variable Text"))
        wcscpy(face, L"Segoe UI Variable Text");
    if (face_exists(L"Segoe UI Variable Display"))
        wcscpy(display, L"Segoe UI Variable Display");
}

static HFONT font_face(float size, int weight, BOOL big)
{
    int px = (int)lroundf(size * g.s);
    for (int i = 0; i < nfonts; i++)
        if (fonts[i].px == px && fonts[i].weight == weight && fonts[i].display == big)
            return fonts[i].font;
    HFONT f = CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, DEFAULT_PITCH, big ? display : face);
    if (nfonts < 16) {
        fonts[nfonts].px = px, fonts[nfonts].weight = weight, fonts[nfonts].display = big,
        fonts[nfonts].font = f;
        nfonts++;
    }
    return f;
}

static HFONT font(float size, int weight)
{
    return font_face(size, weight, FALSE);
}

static void drop_fonts(void)
{
    for (int i = 0; i < nfonts; i++)
        DeleteObject(fonts[i].font);
    nfonts = 0;
}

enum { LEFT = 0, CENTER = 1, RIGHT = 2 };

/* the height a text takes in a width (logical) */
static float text_height(const wchar_t *s, float size, int weight, float w)
{
    RECT rc = {0, 0, (LONG)(w * g.s), 0};
    SelectObject(g.tdc, font(size, weight));
    DrawTextW(g.tdc, s, -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    return (rc.bottom - rc.top) / g.s;
}

static float text_width(const wchar_t *s, float size, int weight)
{
    SIZE sz;
    SelectObject(g.tdc, font(size, weight));
    GetTextExtentPoint32W(g.tdc, s, (int)wcslen(s), &sz);
    return sz.cx / g.s;
}

/* draws text (wrapped to w when wrap) through a coverage mask, so it fades and slides like everything else */
static float text(float x, float y, float w, const wchar_t *s, float size, int weight, uint32_t c, float a,
                  int align, BOOL wrap)
{
    a *= g_alpha;
    float h = wrap ? text_height(s, size, weight, w) : size * 1.45f;
    if (a <= 0.004f)
        return h;
    int x0 = (int)LX(x), y0 = (int)LY(y), x1 = (int)ceilf(LX(x + w)), y1 = (int)ceilf(LY(y + h)) + 2;
    int cx0 = x0 < clip_x0 ? clip_x0 : x0, cy0 = y0 < clip_y0 ? clip_y0 : y0;
    int cx1 = x1 > clip_x1 ? clip_x1 : x1, cy1 = y1 > clip_y1 ? clip_y1 : y1;
    if (cx1 <= cx0 || cy1 <= cy0)
        return h;
    for (int py = cy0; py < cy1; py++)
        memset(g.tpx + (size_t)py * g.fw + cx0, 0, (size_t)(cx1 - cx0) * 4);
    RECT rc = {x0, y0, x1, y1};
    SelectObject(g.tdc, font(size, weight));
    SetTextColor(g.tdc, RGB(255, 255, 255));
    SetBkMode(g.tdc, TRANSPARENT);
    HRGN rgn = CreateRectRgn(cx0, cy0, cx1, cy1);
    SelectClipRgn(g.tdc, rgn);
    UINT flags = DT_NOPREFIX | (wrap ? DT_WORDBREAK : DT_SINGLELINE | DT_END_ELLIPSIS) |
                 (align == CENTER  ? DT_CENTER
                  : align == RIGHT ? DT_RIGHT
                                   : DT_LEFT);
    DrawTextW(g.tdc, s, -1, &rc, flags);
    SelectClipRgn(g.tdc, NULL);
    DeleteObject(rgn);
    GdiFlush();
    for (int py = cy0; py < cy1; py++) {
        uint32_t *src = g.tpx + (size_t)py * g.fw, *dst = g.px + (size_t)py * g.fw;
        for (int px = cx0; px < cx1; px++) {
            uint32_t m = src[px] & 0xff;
            if (m)
                blend(dst + px, c, m / 255.0f * a);
        }
    }
    return h;
}

/* The SYNTH wordmark: heavy capitals cut by two thin waves, the waves of the SynthOS mark; under the lower
   wave the letters take the accent. */
static void wordmark(float x, float y, float size, float a)
{
    a *= g_alpha;
    const wchar_t *s = L"SYNTH";
    if (a <= 0.004f)
        return;
    SIZE sz;
    SelectObject(g.tdc, font_face(size, 700, TRUE));
    GetTextExtentPoint32W(g.tdc, s, 5, &sz);
    int x0 = (int)LX(x), y0 = (int)LY(y), x1 = x0 + sz.cx + 4, y1 = y0 + sz.cy + 2;
    int cx0 = x0 < clip_x0 ? clip_x0 : x0, cy0 = y0 < clip_y0 ? clip_y0 : y0;
    int cx1 = x1 > clip_x1 ? clip_x1 : x1, cy1 = y1 > clip_y1 ? clip_y1 : y1;
    if (cx1 <= cx0 || cy1 <= cy0)
        return;
    for (int py = cy0; py < cy1; py++)
        memset(g.tpx + (size_t)py * g.fw + cx0, 0, (size_t)(cx1 - cx0) * 4);
    SetTextColor(g.tdc, RGB(255, 255, 255));
    SetBkMode(g.tdc, TRANSPARENT);
    HRGN rgn = CreateRectRgn(cx0, cy0, cx1, cy1);
    SelectClipRgn(g.tdc, rgn);
    TextOutW(g.tdc, x0, y0, s, 5);
    SelectClipRgn(g.tdc, NULL);
    DeleteObject(rgn);
    GdiFlush();
    /* the ink's top and bottom (capitals: no descenders), so the waves sit on the letters at any size */
    int top = -1, bottom = -1;
    for (int py = cy0; py < cy1; py++)
        for (int px = cx0; px < cx1; px++)
            if (g.tpx[(size_t)py * g.fw + px] & 0xff) {
                if (top < 0)
                    top = py;
                bottom = py;
                break;
            }
    if (top < 0)
        return;
    /* capitals are about 0.7 of the size; a system that gave a smaller font has the letters scaled up to it
     */
    float H = (float)(bottom - top + 1), want = 0.7f * size * g.s, k = H < 0.85f * want ? want / H : 1;
    int ox1 = x0 + (int)((x1 - x0) * k), oy1 = y0 + (int)((top - y0 + H) * k) + 2;
    ox1 = ox1 > clip_x1 ? clip_x1 : ox1, oy1 = oy1 > clip_y1 ? clip_y1 : oy1;
    float ink_top = y0 + (top - y0) * k, HK = H * k;
    for (int py = cy0; py < oy1; py++) {
        uint32_t *dst = g.px + (size_t)py * g.fw;
        float v = (py + 0.5f - ink_top) / HK, fy = y0 + (py + 0.5f - y0) / k - 0.5f;
        int iy = (int)floorf(fy);
        float ty = fy - iy;
        if (iy < cy0 - 1 || iy >= cy1)
            continue;
        for (int px = cx0; px < ox1; px++) {
            float fx = x0 + (px + 0.5f - x0) / k - 0.5f;
            int ix = (int)floorf(fx);
            float tx = fx - ix, m = 0;
            for (int q = 0; q < 4; q++) {
                int sx = ix + (q & 1), sy = iy + (q >> 1);
                if (sx >= cx0 && sx < cx1 && sy >= cy0 && sy < cy1)
                    m += (g.tpx[(size_t)sy * g.fw + sx] & 0xff) * ((q & 1) ? tx : 1 - tx) *
                         ((q >> 1) ? ty : 1 - ty);
            }
            if (m < 1)
                continue;
            float u = (px - x0) / HK, cov = m / 255.0f, first = 0;
            for (int w = 0; w < 2; w++) {
                float mid = 0.5f + 0.2f * w + 0.035f * sinf(u * 2.4f + 0.6f + w * 1.3f);
                float half = 0.034f - 0.006f * w;
                cov *= clampf((fabsf(v - mid) - half) * HK + 0.5f, 0, 1);
                if (!w)
                    first = mid;
            }
            if (cov > 0)
                blend(dst + px, v > first ? C_ACCENT : C_TEXT, cov * a);
        }
    }
}

/* ---------- the window's surface ---------- */

static void scale_image(const uint8_t *src, uint32_t *dst, int dw, int dh)
{
    /* cover: crop the picture to the window's proportions, then bilinear */
    float sx = (float)BG_W / dw, sy = (float)BG_H / dh, sc = sx < sy ? sx : sy;
    float offx = (BG_W - dw * sc) / 2, offy = (BG_H - dh * sc) / 2;
    for (int y = 0; y < dh; y++) {
        float fy = offy + (y + 0.5f) * sc - 0.5f;
        int iy = (int)fy;
        float ty = fy - iy;
        if (iy < 0)
            iy = 0, ty = 0;
        if (iy >= BG_H - 1)
            iy = BG_H - 2, ty = 1;
        for (int x = 0; x < dw; x++) {
            float fx = offx + (x + 0.5f) * sc - 0.5f;
            int ix = (int)fx;
            float tx = fx - ix;
            if (ix < 0)
                ix = 0, tx = 0;
            if (ix >= BG_W - 1)
                ix = BG_W - 2, tx = 1;
            const uint8_t *p = src + ((size_t)iy * BG_W + ix) * 3;
            uint32_t out = 0;
            for (int ch = 0; ch < 3; ch++) {
                float top = p[ch] + (p[3 + ch] - p[ch]) * tx;
                float bot = p[BG_W * 3 + ch] + (p[BG_W * 3 + 3 + ch] - p[BG_W * 3 + ch]) * tx;
                out |= (uint32_t)(top + (bot - top) * ty + 0.5f) << (16 - 8 * ch);
            }
            dst[(size_t)y * dw + x] = out;
        }
    }
}

/* without a picture: the light grey-blue of the default look */
static void make_fallback(uint32_t *dst, int dw, int dh)
{
    for (size_t i = 0; i < (size_t)dw * dh; i++)
        dst[i] = 0xc4ccd8;
}

#define CARD_X 32
#define CARD_Y 52
#define CARD_W 816
#define CARD_H 496
#define CARD_R 26
#define PAD 40 /* the card's content keeps this far from each of its edges, the buttons too */
#define BTN_H 34
#define BTN_Y (CARD_Y + CARD_H - PAD - BTN_H)
#define BTN_R (CARD_X + CARD_W - PAD)
#define CX (CARD_X + PAD)
#define CW (CARD_W - 2 * PAD)

static void build_base(void)
{
    free(g.sharp);
    g.sharp = malloc((size_t)g.cw * g.ch * 4);
    if (g.wall)
        scale_image(g.wall, g.sharp, g.cw, g.ch);
    else
        make_fallback(g.sharp, g.cw, g.ch);
    uint32_t *saved = g.px;
    g.px = g.base;
    memset(g.base, 0, (size_t)g.fw * g.fh * 4);
    clip_all();
    g_dx = 0, g_alpha = 1;
    float s = g.s, wx = (float)g.ox, wy = (float)g.oy, ww = (float)g.cw, wh = (float)g.ch, wr = 16 * s;
    /* the window's own shadow, then the wallpaper inside its rounded edge */
    shape(g.base, wx, wy + 10 * s, ww, wh, wr, SHADOW, 0, 0.42f, 18 * s);
    for (int y = 0; y < g.ch; y++)
        for (int x = 0; x < g.cw; x++) {
            float d = sd_rrect(x + 0.5f, y + 0.5f, ww / 2, wh / 2, ww / 2, wh / 2, wr);
            float cov = clampf(0.5f - d, 0, 1);
            if (cov <= 0)
                continue;
            uint32_t c = g.sharp[(size_t)y * g.cw + x];
            uint32_t *d32 = g.base + (size_t)(y + g.oy) * g.fw + x + g.ox;
            uint32_t ia = (uint32_t)(cov * 255);
            /* premultiplied, over the shadow */
            uint32_t r = ((c >> 16) & 255) * ia / 255, gg = ((c >> 8) & 255) * ia / 255,
                     b = (c & 255) * ia / 255;
            uint32_t prev = *d32, pa = 255 - ia;
            uint32_t pr = ((prev >> 16) & 255) * pa / 255, pg = ((prev >> 8) & 255) * pa / 255,
                     pb = (prev & 255) * pa / 255, pal = (prev >> 24) * pa / 255;
            *d32 = (b + pb) | (gg + pg) << 8 | (r + pr) << 16 | (ia + pal) << 24;
        }
    shape(g.base, wx, wy, ww, wh, wr, STROKE, 0x000000, 0.16f, 1);
    /* the card: a panel of the system's glass with the soft shadow panels have */
    shape(g.base, LX(CARD_X), LY(CARD_Y + 6), CARD_W * s, CARD_H * s, CARD_R * s, SHADOW, 0, 0.16f, 18 * s);
    glass_dev(g.base, (int)lroundf(LX(CARD_X)), (int)lroundf(LY(CARD_Y)), (int)lroundf(CARD_W * s),
              (int)lroundf(CARD_H * s), (int)lroundf(CARD_R * s), look_panel(), 1);
    g.px = saved;
}

static void resize_surface(void)
{
    UINT dpi = GetDpiForWindow(g.hwnd);
    g.s = dpi ? dpi / 96.0f : 1;
    g.cw = (int)lroundf(BASE_W * g.s), g.ch = (int)lroundf(BASE_H * g.s);
    g.ox = g.oy = (int)lroundf(MARGIN * g.s);
    g.fw = g.cw + 2 * g.ox, g.fh = g.ch + 2 * g.oy;
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = g.fw;
    bi.bmiHeader.biHeight = -g.fh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    if (g.mbmp)
        DeleteObject(g.mbmp), DeleteObject(g.tbmp), DeleteObject(g.abmp);
    if (!g.mdc)
        g.mdc = CreateCompatibleDC(NULL), g.tdc = CreateCompatibleDC(NULL), g.adc = CreateCompatibleDC(NULL);
    g.mbmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.px, NULL, 0);
    g.tbmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.tpx, NULL, 0);
    g.abmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.apx, NULL, 0);
    SelectObject(g.mdc, g.mbmp);
    SelectObject(g.tdc, g.tbmp);
    SelectObject(g.adc, g.abmp);
    free(g.base);
    g.base = malloc((size_t)g.fw * g.fh * 4);
    drop_fonts();
    build_base();
}

/* ---------- widgets ---------- */

static void hit(int id, float x, float y, float w, float h)
{
    if (g_alpha < 0.6f || g.nhits >= 24)
        return;
    g.hits[g.nhits].id = id;
    g.hits[g.nhits].x0 = LX(x), g.hits[g.nhits].y0 = LY(y);
    g.hits[g.nhits].x1 = LX(x + w), g.hits[g.nhits].y1 = LY(y + h);
    g.nhits++;
}

/* how a control under the pointer is lit, as the system's: brighter when hovered, darker while pressed */
static int lift_of(int id)
{
    return g.pressed == id && g.hot == id ? -22 : (int)lroundf(12 * g.hover[id]);
}

enum { B_PRIMARY, B_SECONDARY, B_DANGER };

static void spinner(float cx, float cy, float rad, uint32_t c, float a)
{
    float t = (float)g.now;
    arc(cx, cy, rad, rad * 0.26f, fmodf(t * 5.5f, 6.2831853f), 4.4f, c, a);
    g.animating = TRUE;
}

/* a button of the system's glass: a capsule, the accent's colour when it is the main one */
static void button(int id, float x, float y, float w, float h, const wchar_t *label, int style, BOOL enabled,
                   BOOL busy)
{
    float saved = g_alpha;
    if (!enabled)
        g_alpha *= 0.5f;
    int lift = enabled ? lift_of(id) : 0;
    uint32_t tint = style == B_PRIMARY ? C_ACCENT : style == B_DANGER ? C_RED : 0;
    uint32_t fg = style == B_SECONDARY ? C_TEXT : 0xffffff;
    glass(x, y, w, h, h / 2, look_control(tint, lift));
    if (busy) {
        float tw = text_width(label, 13.5f, 600);
        spinner(x + w / 2 - tw / 2 - 7, y + h / 2, 6.5f, fg, 1);
        text(x + w / 2 - tw / 2 + 8, y + (h - 19.5f) / 2, tw + 4, label, 13.5f, 600, fg, 1, LEFT, FALSE);
    } else {
        text(x + 10, y + (h - 19.5f) / 2, w - 20, label, 13.5f, 600, fg, 1, CENTER, FALSE);
    }
    g_alpha = saved;
    if (enabled && !busy)
        hit(id, x, y, w, h);
}

/* the steps along the top of the card: words, the current one dark, with small chevrons between */
static void steps_row(int current)
{
    const wchar_t *names[4] = {T[S_STEP1], T[S_STEP2], T[S_STEP3], T[S_STEP4]};
    float x = CX, y = CARD_Y + 30;
    for (int i = 0; i < 4; i++) {
        BOOL on = i == current;
        float w = text_width(names[i], 12.5f, on ? 600 : 400);
        text(x, y, w + 4, names[i], 12.5f, on ? 600 : 400, on ? C_TEXT : C_SECOND, on ? 1 : 0.8f, LEFT,
             FALSE);
        x += w + 14;
        if (i < 3) {
            line(x, y + 6, x + 3.5f, y + 9.5f, 1.4f, C_SECOND, 0.6f);
            line(x + 3.5f, y + 9.5f, x, y + 13, 1.4f, C_SECOND, 0.6f);
            x += 17;
        }
    }
}

static void title(float y, const wchar_t *h, const wchar_t *sub)
{
    text(CX, y, CW, h, 26, 700, C_TEXT, 1, LEFT, FALSE);
    if (sub)
        text(CX, y + 44, CW, sub, 14, 400, C_SECOND, 1, LEFT, TRUE);
}

static void buttons(const wchar_t *primary, int style, BOOL enabled, BOOL busy, const wchar_t *secondary)
{
    float pw = fmaxf(132, text_width(primary, 13.5f, 600) + (busy ? 64 : 44));
    button(ID_PRIMARY, BTN_R - pw, BTN_Y, pw, BTN_H, primary, style, enabled, busy);
    if (secondary) {
        float sw = fmaxf(110, text_width(secondary, 13.5f, 600) + 44);
        button(ID_SECONDARY, BTN_R - pw - 10 - sw, BTN_Y, sw, BTN_H, secondary, B_SECONDARY, TRUE, FALSE);
    }
}

/* a group of rows, as the system's lists and Settings draw them */
static void group(float x, float y, float w, float h)
{
    rrect(x, y, w, h, 12, 0xffffff, 0.55f);
    rstroke(x, y, w, h, 12, 0x000000, 0.07f, 1);
}

static void separator(float x, float y, float w)
{
    rrect(x, y, w, 1, 0, 0x000000, 0.08f);
}

static void check(float cx, float cy, float rad, float t, uint32_t c, float a)
{
    /* the tick draws itself as t goes 0..1 */
    float ax = cx - rad * 0.42f, ay = cy + rad * 0.02f, bx = cx - rad * 0.1f, by = cy + rad * 0.34f,
          ex = cx + rad * 0.46f, ey = cy - rad * 0.3f;
    float t1 = clampf(t * 2.2f, 0, 1), t2 = clampf((t - 0.45f) * 1.8f, 0, 1);
    float lw = rad * 0.2f;
    if (t1 > 0)
        line(ax, ay, ax + (bx - ax) * t1, ay + (by - ay) * t1, lw, c, a);
    if (t2 > 0)
        line(bx, by, bx + (ex - bx) * t2, by + (ey - by) * t2, lw, c, a);
}

/* the small coloured squares in front of rows, with a white symbol */
enum { SYM_WINDOWS, SYM_POWER, SYM_UNDO };

static void badge(float x, float y, uint32_t c, int sym)
{
    rrect(x, y, 26, 26, 7, c, 1);
    float cx = x + 13, cy = y + 13;
    switch (sym) {
    case SYM_WINDOWS:
        for (int i = 0; i < 4; i++)
            rrect(cx - 6.5f + (i & 1) * 7, cy - 6.5f + (i >> 1) * 7, 6, 6, 1, 0xffffff, 1);
        break;
    case SYM_POWER:
        arc(cx, cy + 0.5f, 6.5f, 1.8f, 0.6f, 5.1f, 0xffffff, 1);
        line(cx, cy - 7.5f, cx, cy - 1, 1.8f, 0xffffff, 1);
        break;
    case SYM_UNDO:
        arc(cx + 1, cy + 1, 6, 1.8f, 4.6f, 4.4f, 0xffffff, 1);
        line(cx - 6.5f, cy - 5.5f, cx - 5, cy - 0.5f, 1.8f, 0xffffff, 1);
        line(cx - 5, cy - 0.5f, cx - 0.5f, cy - 2.5f, 1.8f, 0xffffff, 1);
        break;
    }
}

/* ---------- pages ---------- */

/* parts of a page come in one after another: each rises a little and fades in, on the system's spring */
static float enter(float appear, float delay, float *rise)
{
    float t = clampf((appear - delay) / 0.45f, 0, 1);
    *rise = (1 - ease_spring(t)) * 14;
    return ease_out(t * 2);
}

static void page_welcome(float appear)
{
    float rise, a = enter(appear, 0, &rise);
    wordmark(CX - 4, CARD_Y + 44 + rise, 84, a);
    a = enter(appear, 0.08f, &rise);
    text(CX, CARD_Y + 160 + rise, 600, T[S_SUB], 15, 400, C_SECOND, a, LEFT, TRUE);
    a = enter(appear, 0.16f, &rise);
    float y = CARD_Y + 232 + rise, rh = 44;
    float saved = g_alpha;
    g_alpha *= a;
    group(CX, y, 440, rh * 3);
    static const uint32_t colors[3] = {C_ACCENT, C_GREEN, C_ORANGE};
    for (int i = 0; i < 3; i++) {
        badge(CX + 12, y + i * rh + 9, colors[i], i);
        text(CX + 50, y + i * rh + 12, 380, T[S_F1 + i], 14, 400, C_TEXT, 1, LEFT, FALSE);
        if (i < 2)
            separator(CX + 50, y + (i + 1) * rh, 390);
    }
    g_alpha = saved;
    if (g.installed)
        text(CX, BTN_Y + 8, 360, T[S_INSTALLED], 13, 400, 0xc26a00, 1, LEFT, FALSE);
    BOOL ready = g.probe != 0;
    buttons(ready ? T[S_START] : T[S_CHECKING], B_PRIMARY, ready, !ready, g.installed ? T[S_REMOVE] : NULL);
}

static void drive_icon(float x, float y, BOOL free_space)
{
    rrect(x, y + 5, 30, 20, 5, 0x8e8e93, 0.9f);
    rrect(x + 1, y + 6, 28, 9, 4, 0xffffff, 0.18f);
    if (free_space) {
        line(x + 15, y + 10, x + 15, y + 20, 1.8f, 0xffffff, 1);
        line(x + 10, y + 15, x + 20, y + 15, 1.8f, 0xffffff, 1);
    } else {
        line(x + 6, y + 19, x + 17, y + 19, 1.8f, 0xffffff, 0.9f);
        circle(x + 24, y + 19, 1.8f, C_GREEN, 1);
    }
}

/* a radio of the system's glass: the accent with a white dot when chosen */
static void radio(int id, float cx, float cy, BOOL on)
{
    glass(cx - 8, cy - 8, 16, 16, 8, look_control(on ? C_ACCENT : 0, lift_of(id)));
    if (on)
        circle(cx, cy, 3, 0xffffff, 1);
}

static void page_place(float appear)
{
    (void)appear;
    steps_row(1);
    title(CARD_Y + 66, T[S_PLACE_H], T[S_PLACE_SUB]);
    float x = CX, w = CW, y0 = CARD_Y + 132, rowh = 54;
    int n = g.nplaces > 3 ? 3 : g.nplaces;
    if (!n)
        return;
    group(x, y0, w, rowh * n);
    /* the chosen row is lit, and the light slides from row to row */
    float target = y0 + g.sel * rowh;
    if (g.sel_y == 0)
        g.sel_y = target;
    approach(&g.sel_y, target, 16);
    rrect(x + 4, g.sel_y + 4, w - 8, rowh - 8, 9, C_ACCENT, 0.1f);
    for (int i = 0; i < n; i++) {
        struct place *p = &g.places[i];
        float y = y0 + i * rowh;
        wchar_t head[128], info[256];
        hit(ID_PLACE0 + i, x, y, w, rowh);
        if (g.hover[ID_PLACE0 + i] > 0.01f && i != g.sel)
            rrect(x + 4, y + 4, w - 8, rowh - 8, 9, 0x000000, 0.04f * g.hover[ID_PLACE0 + i]);
        drive_icon(x + 16, y + 12, !p->letter);
        if (p->letter) {
            _snwprintf(head, 128, T[S_DRIVE], p->letter);
            if (p->label[0]) {
                size_t l = wcslen(head);
                _snwprintf(head + l, 128 - l, L"  «%s»", p->label);
            }
        } else {
            _snwprintf(head, 128, T[S_FREEDISK], p->disk);
        }
        _snwprintf(info, 256, T[S_INFO], p->disk_name, p->total_gb, p->free_gb);
        text(x + 60, y + 8, w - 230, head, 14.5f, 600, C_TEXT, 1, LEFT, FALSE);
        text(x + 60, y + 29, w - 120, info, 12.5f, 400, C_SECOND, 1, LEFT, FALSE);
        if (p->system)
            text(x + w - 170, y + 18, 124, T[S_SYSTEM], 12, 400, C_SECOND, 1, RIGHT, FALSE);
        radio(ID_PLACE0 + i, x + w - 24, y + rowh / 2, i == g.sel);
        if (i < n - 1)
            separator(x + 60, y + rowh, w - 60);
    }

    /* the size: a slider over a bar of what the drive holds and what SynthOS takes */
    struct place *p = &g.places[g.sel];
    float sy = y0 + n * rowh + 20;
    wchar_t buf[64];
    approach(&g.size_shown, (float)g.size_gb, 18);
    text(x, sy, 300, T[S_SIZE], 14, 600, C_TEXT, 1, LEFT, FALSE);
    _snwprintf(buf, 64, L"%d %s", (int)lroundf(g.size_shown), T[S_GB]);
    text(x + w - 200, sy - 2, 200, buf, 17, 600, C_TEXT, 1, RIGHT, FALSE);
    float by = sy + 32, bh = 10;
    double total = p->letter ? p->total_gb : p->free_gb;
    if (total <= 0)
        total = 1;
    float used_w = p->letter ? (float)((p->total_gb - p->free_gb) / total) * w : 0;
    float syn_w = (float)(g.size_shown / total) * w;
    glass(x, by, w, bh, bh / 2, look_control(0, -6));
    if (used_w > 2)
        rrect(x + 1, by + 1, used_w - 1, bh - 2, (bh - 2) / 2, 0x8e8e93, 0.85f);
    if (syn_w > 2)
        rrect(x + w - syn_w, by + 1, syn_w - 1, bh - 2, (bh - 2) / 2, C_ACCENT, 1);
    /* the knob, a lens like the system's slider has, sits on the edge of the SynthOS part */
    float kx = x + w - syn_w;
    kx = kx < x + 13 ? x + 13 : kx > x + w - 13 ? x + w - 13 : kx;
    rshadow(kx - 13, by + bh / 2 - 8, 26, 18, 9, 0x000000, 0.22f, 5);
    glass(kx - 13, by + bh / 2 - 9, 26, 18, 9, look_control(0xffffff, g.dragging ? -10 : 18));
    hit(ID_SLIDER, x, by - 12, w, bh + 24);
    float ly = by + bh + 14, lx = x;
    if (p->letter) {
        circle(lx + 5, ly + 8, 4, 0x8e8e93, 1);
        text(lx + 14, ly, 120, T[S_USED], 12, 400, C_SECOND, 1, LEFT, FALSE);
        lx += 26 + text_width(T[S_USED], 12, 400);
        circle(lx + 5, ly + 8, 4, 0xffffff, 1);
        rstroke(lx + 1, ly + 4, 8, 8, 4, 0x000000, 0.15f, 1);
        text(lx + 14, ly, 120, T[S_FREE], 12, 400, C_SECOND, 1, LEFT, FALSE);
        lx += 26 + text_width(T[S_FREE], 12, 400);
    }
    circle(lx + 5, ly + 8, 4, C_ACCENT, 1);
    text(lx + 14, ly, 120, L"SynthOS", 12, 400, C_SECOND, 1, LEFT, FALSE);
    _snwprintf(buf, 64, L"%d – %d %s", g.min_gb, p->max, T[S_GB]);
    text(x + w - 200, ly, 200, buf, 12, 400, C_SECOND, 1, RIGHT, FALSE);
    buttons(T[S_NEXT], B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

/* a row of the review: the name on the left, the value after it, wrapped */
static float review_row(float y, const wchar_t *k, const wchar_t *v, BOOL last)
{
    float vx = CX + 16 + 170, vw = CW - 32 - 170;
    float h = text_height(v, 14, 400, vw) + 22;
    text(CX + 16, y + 11, 160, k, 14, 400, C_SECOND, 1, LEFT, FALSE);
    text(vx, y + 11, vw, v, 14, 600, C_TEXT, 1, LEFT, TRUE);
    if (!last)
        separator(CX + 16, y + h, CW - 16);
    return h;
}

static float review_h(const wchar_t *v)
{
    return text_height(v, 14, 400, CW - 32 - 170) + 22;
}

static float note(float y, const wchar_t *s, uint32_t dot)
{
    float h = text_height(s, 13, 400, CW - 52) + 22;
    group(CX, y, CW, h);
    circle(CX + 20, y + 20, 4, dot, 1);
    text(CX + 36, y + 11, CW - 52, s, 13, 400, C_TEXT, 0.85f, LEFT, TRUE);
    return h;
}

static void page_review(float appear)
{
    (void)appear;
    steps_row(2);
    title(CARD_Y + 66, T[S_REVIEW_H], NULL);
    struct place *p = &g.places[g.sel];
    wchar_t where[192], size[64], win[160];
    if (p->letter)
        _snwprintf(where, 192, L"%c:%s%s  ·  %s", p->letter, p->label[0] ? L"  " : L"", p->label,
                   p->disk_name);
    else
        _snwprintf(where, 192, T[S_FREEDISK], p->disk), wcscat(where, L"  ·  "), wcscat(where, p->disk_name);
    _snwprintf(size, 64, L"%d %s", g.size_gb, T[S_GB]);
    if (p->letter)
        _snwprintf(win, 160, T[S_R_WIN_V], p->letter, g.size_gb);
    else
        wcscpy(win, T[S_R_WIN_FREE]);
    float y = CARD_Y + 118;
    group(CX, y, CW, review_h(where) + review_h(size) + review_h(T[S_R_START_V]) + review_h(win));
    y += review_row(y, T[S_R_WHERE], where, FALSE);
    y += review_row(y, T[S_R_SIZE], size, FALSE);
    y += review_row(y, T[S_R_START], T[S_R_START_V], FALSE);
    y += review_row(y, T[S_R_WIN], win, TRUE) + 12;
    if (g.secure)
        y += note(y, T[g.shim ? S_SECURE : S_NOSHIM], g.shim ? C_ACCENT : C_ORANGE) + 10;
    if (g.bitlocker)
        note(y, T[S_BITLOCKER], C_GREEN);
    buttons(T[S_INSTALL], B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

static void step_list(float y, const int *names, int count)
{
    float rh = 44;
    group(CX, y, CW, rh * count);
    for (int i = 0; i < count; i++) {
        float cy = y + i * rh + rh / 2, x = CX + 16;
        BOOL done = i < g.steps_done, active = i == g.step && !done && g.busy;
        if (done) {
            circle(x + 11, cy, 11, C_GREEN, 1);
            check(x + 11, cy, 11, 1, 0xffffff, 1);
        } else if (active) {
            spinner(x + 11, cy, 8, C_TEXT, 0.8f);
        } else {
            rstroke(x, cy - 11, 22, 22, 11, C_SECOND, 0.5f, 1.5f);
        }
        text(x + 36, cy - 10, 500, T[names[i]], 14, active ? 600 : 400, done || active ? C_TEXT : C_SECOND, 1,
             LEFT, FALSE);
        if (i < count - 1)
            separator(x + 36, y + (i + 1) * rh, CW - 52);
    }
}

/* the system's progress bar: a groove of glass filling with the accent */
static void progress_bar(float y, float frac)
{
    float h = 10;
    glass(CX, y, CW, h, h / 2, look_control(0, -6));
    if (frac > 0.005f)
        rrect(CX + 1, y + 1, fmaxf((CW - 2) * frac, h - 2), h - 2, (h - 2) / 2, C_ACCENT, 1);
}

static void page_install(float appear)
{
    (void)appear;
    steps_row(3);
    title(CARD_Y + 66, T[S_ING_H], T[S_ING_SUB]);
    static const int names[4] = {S_ST_SPACE, S_ST_COPY, S_ST_EFI, S_ST_BOOT};
    static const float weight[4] = {0.1f, 0.75f, 0.08f, 0.07f};
    float total = 0;
    for (int i = 0; i < 4; i++)
        total += i < g.steps_done ? weight[i]
                 : i == g.step    ? weight[i] * (i == 1 ? (float)g.pct / 100 : 0.3f)
                                  : 0;
    float shown = (float)g.pct_shown;
    approach(&shown, total, 4);
    g.pct_shown = shown;
    wchar_t buf[16];
    _snwprintf(buf, 16, L"%d%%", (int)(shown * 100 + 0.5f));
    text(CX, CARD_Y + 140, 300, buf, 30, 700, C_TEXT, 1, LEFT, FALSE);
    progress_bar(CARD_Y + 192, shown);
    step_list(CARD_Y + 226, names, 4);
}

/* a round mark that springs in: a green tick or a red exclamation */
static void big_mark(float appear, BOOL ok)
{
    float cx = CX + 32, cy = CARD_Y + 96, t = ease_spring(clampf(appear * 2.2f, 0, 1));
    float a = ease_out(clampf(appear * 4, 0, 1));
    circle(cx, cy, 32 * (0.6f + 0.4f * t), ok ? C_GREEN : C_RED, a);
    if (ok) {
        check(cx, cy, 32, clampf(appear * 1.8f - 0.25f, 0, 1), 0xffffff, 1);
    } else {
        line(cx, cy - 13, cx, cy + 4, 5, 0xffffff, a);
        circle(cx, cy + 13, 3, 0xffffff, a);
    }
}

static void result_text(float appear, const wchar_t *h, const wchar_t *sub)
{
    float rise, a = enter(appear, 0.1f, &rise);
    text(CX, CARD_Y + 152 + rise, CW, h, 26, 700, C_TEXT, a, LEFT, FALSE);
    a = enter(appear, 0.18f, &rise);
    text(CX, CARD_Y + 198 + rise, 600, sub, 14.5f, 400, C_SECOND, a, LEFT, TRUE);
}

static void page_done(float appear)
{
    big_mark(appear, TRUE);
    result_text(appear, T[S_DONE_H], T[S_DONE_SUB]);
    if (g.secure && g.shim) {
        float rise, a = enter(appear, 0.26f, &rise), saved = g_alpha;
        g_alpha *= a;
        note(CARD_Y + 270 + rise, T[S_SECURE], C_ACCENT);
        g_alpha = saved;
    }
    buttons(T[S_RESTART], B_PRIMARY, TRUE, FALSE, T[S_LATER]);
}

static void page_error(float appear)
{
    big_mark(appear, FALSE);
    float rise, a = enter(appear, 0.1f, &rise);
    text(CX, CARD_Y + 152 + rise, CW, T[S_ERR_H], 26, 700, C_TEXT, a, LEFT, FALSE);
    text(CX, CARD_Y + 198 + rise, CW, g.error[0] ? g.error : T[S_ERR_GENERIC], 14, 400, C_TEXT, 0.85f * a,
         LEFT, TRUE);
    buttons(T[S_CLOSE], B_SECONDARY, TRUE, FALSE, NULL);
}

static void page_remove(float appear)
{
    (void)appear;
    float cx = CX + 32, cy = CARD_Y + 96;
    circle(cx, cy, 32, C_RED, 1);
    line(cx - 12, cy, cx + 12, cy, 5, 0xffffff, 1);
    title(CARD_Y + 152, T[S_RM_H], T[S_RM_SUB]);
    buttons(T[S_RM_GO], B_DANGER, TRUE, FALSE, T[S_CANCEL]);
}

static void page_removing(float appear)
{
    (void)appear;
    title(CARD_Y + 66, T[S_RMING_H], T[S_ING_SUB]);
    static const int names[3] = {S_RM_BOOT, S_RM_EFI, S_RM_SPACE};
    step_list(CARD_Y + 150, names, 3);
}

static void page_removed(float appear)
{
    big_mark(appear, TRUE);
    result_text(appear, T[S_RMD_H], T[S_RMD_SUB]);
    buttons(T[S_CLOSE], B_PRIMARY, TRUE, FALSE, NULL);
}

static void draw_page(int page, float appear)
{
    switch (page) {
    case P_WELCOME:
        page_welcome(appear);
        break;
    case P_PLACE:
        page_place(appear);
        break;
    case P_REVIEW:
        page_review(appear);
        break;
    case P_INSTALL:
        page_install(appear);
        break;
    case P_DONE:
        page_done(appear);
        break;
    case P_ERROR:
        page_error(appear);
        break;
    case P_REMOVE:
        page_remove(appear);
        break;
    case P_REMOVING:
        page_removing(appear);
        break;
    case P_REMOVED:
        page_removed(appear);
        break;
    }
}

/* ---------- a frame ---------- */

/* the window buttons of the system: red, yellow and green lights; their marks show while the pointer is on
   them. The window does not zoom, so the green one is greyed out, as on a Mac. */
static void window_controls(void)
{
    float hv = fmaxf(g.hover[ID_CLOSE], g.hover[ID_MIN]), y = 22;
    static const uint32_t lights[3] = {0xff5f57, 0xfebc2e, 0x28c840};
    for (int i = 0; i < 3; i++) {
        float cx = 22 + i * 20;
        uint32_t c = i == 2 ? 0xd2d2d6 : lights[i];
        circle(cx, y, 6.5f, cmix(c, 0, 22), 1);
        circle(cx, y, 5.6f, c, 1);
    }
    if (hv > 0.02f) {
        line(19.5f, y - 2.5f, 24.5f, y + 2.5f, 1.3f, 0x7a0c06, hv);
        line(24.5f, y - 2.5f, 19.5f, y + 2.5f, 1.3f, 0x7a0c06, hv);
        line(39, y, 45, y, 1.3f, 0x8a5a00, hv);
    }
    hit(ID_CLOSE, 14, 12, 18, 20);
    hit(ID_MIN, 34, 12, 18, 20);
    text(0, 13, BASE_W, T[S_TITLE], 13, 600, C_TEXT, 0.85f, CENTER, FALSE);
}

/* The window opens and closes as the system's do (wm.c): opening, it grows from 92% on the spring, rising 18
   px and fading in over its first half, in 170 ms; closing, it shrinks to 96% and fades out in 140 ms. */
#define OPEN_S 0.17
#define CLOSE_S 0.14

static void present(void)
{
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    float t = clampf((float)((g.now - g.open_t0) / OPEN_S), 0, 1), scale = 1, dy = 0, fade = 1;
    if (g.closing) {
        float e = ease_in_out(clampf((float)((g.now - g.close_t0) / CLOSE_S), 0, 1));
        scale = 1 - 0.04f * e, dy = 10 * e, fade = 1 - e;
    } else if (t < 1) {
        float e = ease_spring(t);
        scale = 0.92f + 0.08f * e, dy = 18 * (1 - e), fade = ease_out(fminf(1, t * 2));
    }
    HDC src = g.mdc;
    if (scale != 1 || dy != 0) {
        /* the frame scaled about its centre (premultiplied, so a plain bilinear mix) */
        float cx = g.fw / 2.0f, cy = g.fh / 2.0f, inv = 1 / scale, ddy = dy * g.s;
        for (int y = 0; y < g.fh; y++) {
            float fy = cy + (y + 0.5f - cy - ddy) * inv - 0.5f;
            int iy = (int)floorf(fy);
            int ty = (int)((fy - iy) * 256);
            uint32_t *out = g.apx + (size_t)y * g.fw;
            for (int x = 0; x < g.fw; x++) {
                float fx = cx + (x + 0.5f - cx) * inv - 0.5f;
                int ix = (int)floorf(fx), tx = (int)((fx - ix) * 256);
                uint32_t q[4] = {0, 0, 0, 0};
                for (int k = 0; k < 4; k++) {
                    int sx = ix + (k & 1), sy = iy + (k >> 1);
                    if (sx >= 0 && sy >= 0 && sx < g.fw && sy < g.fh)
                        q[k] = g.px[(size_t)sy * g.fw + sx];
                }
                uint32_t w0 = (uint32_t)((256 - tx) * (256 - ty)) >> 8, w1 = (uint32_t)(tx * (256 - ty)) >> 8,
                         w2 = (uint32_t)((256 - tx) * ty) >> 8, w3 = (uint32_t)(tx * ty) >> 8;
                uint32_t rb = ((q[0] & 0xff00ffu) * w0 + (q[1] & 0xff00ffu) * w1 + (q[2] & 0xff00ffu) * w2 +
                               (q[3] & 0xff00ffu) * w3) >>
                              8;
                uint32_t ag = ((q[0] >> 8 & 0xff00ffu) * w0 + (q[1] >> 8 & 0xff00ffu) * w1 +
                               (q[2] >> 8 & 0xff00ffu) * w2 + (q[3] >> 8 & 0xff00ffu) * w3) >>
                              8;
                out[x] = (rb & 0xff00ffu) | (ag & 0xff00ffu) << 8;
            }
        }
        GdiFlush();
        src = g.adc;
    }
    bf.SourceConstantAlpha = (BYTE)(255 * clampf(fade, 0, 1));
    SIZE size = {g.fw, g.fh};
    POINT zero = {0, 0};
    UpdateLayeredWindow(g.hwnd, NULL, NULL, &size, src, &zero, 0, &bf, ULW_ALPHA);
}

/* the page slide of the system's first setup (setup.c): a critically damped spring, stiffness 300, moving the
   new page in from a quarter of the card's width */
static void slide_step(void)
{
    double dt = (g.now - g.last) * 1000;
    if (dt > 64)
        dt = 64;
    const double k = 300, c = 34;
    while (dt > 0) {
        double step = dt < 2 ? dt : 2;
        double accel = k * (0 - g.slide) - c * g.slide_v;
        g.slide_v += accel * step / 1000;
        g.slide += g.slide_v * step / 1000;
        dt -= step;
    }
    if (fabs(g.slide) < 0.25 && fabs(g.slide_v) < 4)
        g.slide = g.slide_v = 0;
    if (g.slide != 0)
        g.animating = TRUE;
}

static void render(void)
{
    g.last = g.now ? g.now : now_s();
    g.now = now_s();
    g.animating = FALSE;
    memcpy(g.px, g.base, (size_t)g.fw * g.fh * 4);
    g.nhits = 0;
    clip_all();
    g_dx = 0, g_alpha = 1;

    for (int i = 1; i < ID_MAX; i++)
        approach(&g.hover[i], (float)(g.hot == i && (g.pressed == ID_NONE || g.pressed == i)), 18);

    window_controls();

    /* the card's content */
    clip_x0 = (int)LX(CARD_X), clip_x1 = (int)LX(CARD_X + CARD_W);
    clip_y0 = (int)LY(CARD_Y), clip_y1 = (int)LY(CARD_Y + CARD_H);
    float shake = 0;
    if (g.shake_t0 > 0 && g.now - g.shake_t0 < 0.45) {
        float t = (float)(g.now - g.shake_t0) / 0.45f;
        shake = sinf(t * 28) * 9 * (1 - t);
        g.animating = TRUE;
    }
    slide_step();
    g_dx = (float)(g.slide * CARD_W / 1024 / 4) + shake;
    g_alpha = 1 - (float)fabs(g.slide) / 1024;
    float open = (float)((g.now - g.open_t0) / 0.6);
    float appear = (float)((g.now - g.page_t0) / 0.9);
    if (g.page == P_WELCOME)
        appear = fminf(appear, open);
    if (appear < 1.2f)
        g.animating = TRUE;
    draw_page(g.page, clampf(appear, 0, 1.2f));
    g_dx = 0, g_alpha = 1;
    clip_all();

    if (g.now - g.open_t0 < OPEN_S)
        g.animating = TRUE;
    if (g.closing) {
        g.animating = TRUE;
        if (g.now - g.close_t0 > CLOSE_S + 0.02) {
            DestroyWindow(g.hwnd);
            return;
        }
    }
    present();
    if (g.animating)
        SetEvent(g.wake);
}

/* frames follow the display: DwmFlush returns at each vertical blank */
static DWORD WINAPI pacer(void *arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(g.wake, INFINITE);
        if (FAILED(DwmFlush()))
            Sleep(8);
        if (!InterlockedExchange(&g.frame_pending, 1))
            PostMessageW(g.hwnd, WM_APP_FRAME, 0, 0);
    }
    return 0;
}

static void go(int page, int dir)
{
    g.prev_page = g.page;
    g.page = page;
    g.dir_sign = dir;
    g.page_t0 = now_s();
    g.slide = dir * 1024.0, g.slide_v = 0;
    g.hot = g.pressed = ID_NONE;
    SetEvent(g.wake);
}

/* ---------- the payload and the scripts ---------- */

static HANDLE open_self(void)
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    return CreateFileW(self, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL read_at(HANDLE f, uint64_t at, void *buf, DWORD n)
{
    LARGE_INTEGER pos;
    DWORD got = 0;
    pos.QuadPart = (LONGLONG)at;
    return SetFilePointerEx(f, pos, NULL, FILE_BEGIN) && ReadFile(f, buf, n, &got, NULL) && got == n;
}

/* the payload: "SYNTHPK1" and its start in the last 16 bytes; entries are a name (u32 length, UTF-8), a u64
   size and the bytes; a zero length ends them */
static uint64_t payload_start(HANDLE f)
{
    LARGE_INTEGER size;
    char tail[16];
    if (!GetFileSizeEx(f, &size) || size.QuadPart < 16 || !read_at(f, size.QuadPart - 16, tail, 16) ||
        memcmp(tail, "SYNTHPK1", 8))
        return 0;
    uint64_t at;
    memcpy(&at, tail + 8, 8);
    return at;
}

/* calls back for every entry; the callback reads the bytes itself */
static void each_entry(HANDLE f, BOOL (*fn)(HANDLE, const char *, uint64_t, uint64_t))
{
    uint64_t at = payload_start(f);
    if (!at)
        return;
    for (;;) {
        uint32_t len;
        char name[260];
        uint64_t size;
        if (!read_at(f, at, &len, 4) || !len || len >= sizeof(name) || !read_at(f, at + 4, name, len))
            return;
        name[len] = 0;
        if (!read_at(f, at + 4 + len, &size, 8))
            return;
        uint64_t data = at + 12 + len;
        if (!fn(f, name, data, size))
            return;
        at = data + size;
    }
}

static BOOL take_wallpaper(HANDLE f, const char *name, uint64_t at, uint64_t size)
{
    uint8_t **slot = !strcmp(name, "bg/sharp.rgb") ? &g.wall : NULL;
    if (slot && size == (uint64_t)BG_W * BG_H * 3) {
        *slot = malloc((size_t)size);
        if (*slot && !read_at(f, at, *slot, (DWORD)size))
            free(*slot), *slot = NULL;
    }
    return TRUE;
}

static BOOL has_scripts;

static BOOL find_scripts(HANDLE f, const char *name, uint64_t at, uint64_t size)
{
    (void)f, (void)at, (void)size;
    if (!strcmp(name, "install.ps1"))
        has_scripts = TRUE;
    return TRUE;
}

static BOOL extract(HANDLE f, const char *name, uint64_t at, uint64_t size)
{
    if (!strncmp(name, "bg/", 3))
        return TRUE;
    wchar_t wname[260], path[MAX_PATH * 2];
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 260);
    for (wchar_t *c = wname; *c; c++)
        if (*c == '/')
            *c = '\\';
    _snwprintf(path, MAX_PATH * 2, L"%s\\%s", g.dir, wname);
    wchar_t *slash = wcsrchr(path, '\\');
    if (slash) {
        *slash = 0;
        CreateDirectoryW(path, NULL);
        *slash = '\\';
    }
    HANDLE out = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (out == INVALID_HANDLE_VALUE)
        return FALSE;
    static uint8_t buf[1 << 20];
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)at;
    SetFilePointerEx(f, pos, NULL, FILE_BEGIN);
    BOOL ok = TRUE;
    while (size && ok) {
        DWORD n = size > sizeof(buf) ? sizeof(buf) : (DWORD)size, got = 0, put = 0;
        ok = ReadFile(f, buf, n, &got, NULL) && got == n && WriteFile(out, buf, n, &put, NULL) && put == n;
        size -= n;
    }
    CloseHandle(out);
    return ok;
}

static DWORD WINAPI unpack(void *arg)
{
    (void)arg;
    HANDLE f = open_self();
    if (f != INVALID_HANDLE_VALUE)
        each_entry(f, find_scripts);
    /* only a full Setup carries the system; the one in the zip uses the files beside it */
    BOOL packed = has_scripts;
    if (packed) {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        _snwprintf(g.dir, MAX_PATH, L"%sSynthOS-Setup", tmp);
        CreateDirectoryW(g.dir, NULL);
        each_entry(f, extract);
    }
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    PostMessageW(g.hwnd, WM_APP_UNPACKED, packed, 0);
    return 0;
}

static void cleanup_dir(void)
{
    if (!g.unpacked || g.busy || !g.dir[0])
        return;
    static const wchar_t *const files[] = {L"install.ps1",      L"uninstall.ps1",   L"system.img",
                                           L"EFI\\grubx64.efi", L"EFI\\KERNEL.BIN", L"EFI\\shimx64.efi",
                                           L"EFI\\mmx64.efi",   L"EFI\\SHIM.TXT",   L"EFI\\synthos-key.cer"};
    wchar_t path[MAX_PATH * 2];
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        _snwprintf(path, MAX_PATH * 2, L"%s\\%s", g.dir, files[i]);
        DeleteFileW(path);
    }
    _snwprintf(path, MAX_PATH * 2, L"%s\\EFI", g.dir);
    RemoveDirectoryW(path);
    RemoveDirectoryW(g.dir);
}

enum { RUN_PROBE, RUN_INSTALL, RUN_REMOVE };
static struct {
    wchar_t cmd[2048];
    int kind;
} job;
static wchar_t last_output[1024];

static DWORD WINAPI run_script(void *arg)
{
    (void)arg;
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    HANDLE rd, wr;
    DWORD code = 1;
    if (!CreatePipe(&rd, &wr, &sa, 0))
        goto out;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {0};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    if (!CreateProcessW(NULL, job.cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, g.dir, &si, &pi)) {
        wchar_t *w = malloc(160 * sizeof(wchar_t));
        if (w) {
            _snwprintf(w, 160, L"@@FAIL Windows PowerShell did not start (error %lu).", GetLastError());
            PostMessageW(g.hwnd, WM_APP_LINE, job.kind, (LPARAM)w);
        }
        CloseHandle(rd), CloseHandle(wr);
        goto out;
    }
    CloseHandle(wr);
    char buf[4096], line[8192];
    size_t used = 0;
    DWORD n;
    while (ReadFile(rd, buf, sizeof(buf), &n, NULL) && n) {
        for (DWORD i = 0; i < n; i++) {
            if (buf[i] == '\n' || used == sizeof(line) - 1) {
                line[used] = 0;
                if (used && line[used - 1] == '\r')
                    line[used - 1] = 0;
                int wl = MultiByteToWideChar(CP_UTF8, 0, line, -1, NULL, 0);
                wchar_t *w = malloc((size_t)wl * sizeof(wchar_t));
                if (w) {
                    MultiByteToWideChar(CP_UTF8, 0, line, -1, w, wl);
                    PostMessageW(g.hwnd, WM_APP_LINE, job.kind, (LPARAM)w);
                }
                used = 0;
            } else {
                line[used++] = buf[i];
            }
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
out:
    PostMessageW(g.hwnd, WM_APP_EXIT, job.kind, code);
    return 0;
}

/* --demo: made-up answers and a pretend install, to look at every screen without touching a disk */
static BOOL demo;

static DWORD WINAPI demo_script(void *arg)
{
    int kind = (int)(intptr_t)arg;
    static const char *const probe =
        "@@PROBE {\"minGB\":3,\"secure\":true,\"shim\":true,\"bitlocker\":true,\"installed\":true,"
        "\"places\":[{\"key\":\"C\",\"letter\":\"C\",\"label\":\"Windows\",\"disk\":0,"
        "\"diskName\":\"Samsung SSD 980 PRO 1TB\",\"diskGB\":931.5,\"max\":402,\"totalGB\":930.2,"
        "\"freeGB\":417.6,\"system\":true},{\"key\":\"D\",\"letter\":\"D\",\"label\":\"Games\","
        "\"disk\":1,\"diskName\":\"WD Blue SN570\",\"diskGB\":465.8,\"max\":120,\"totalGB\":465.8,"
        "\"freeGB\":121.3,\"system\":false},{\"key\":\"FREE1\",\"letter\":\"\",\"label\":\"\","
        "\"disk\":1,\"diskName\":\"WD Blue SN570\",\"diskGB\":465.8,\"max\":48,\"totalGB\":48,"
        "\"freeGB\":48,\"system\":false}]}";
    const char *script[64];
    int n = 0;
    char pct[64][16];
    if (kind == RUN_PROBE) {
        Sleep(1500);
        script[n++] = probe;
    } else if (kind == RUN_INSTALL) {
        script[n++] = "@@STEP space";
        for (int i = 0; i <= 100; i += 4) {
            snprintf(pct[i / 4], 16, "@@PCT %d", i);
            script[n++] = i == 0 ? "@@STEP copy" : pct[i / 4];
        }
        script[n++] = "@@STEP efi";
        script[n++] = "@@STEP boot";
        script[n++] = "@@DONE";
    } else {
        script[n++] = "@@STEP boot";
        script[n++] = "@@STEP efi";
        script[n++] = "@@STEP space";
        script[n++] = "@@DONE";
    }
    for (int i = 0; i < n; i++) {
        Sleep(kind == RUN_PROBE ? 0 : 260);
        int wl = MultiByteToWideChar(CP_UTF8, 0, script[i], -1, NULL, 0);
        wchar_t *w = malloc((size_t)wl * sizeof(wchar_t));
        MultiByteToWideChar(CP_UTF8, 0, script[i], -1, w, wl);
        PostMessageW(g.hwnd, WM_APP_LINE, kind, (LPARAM)w);
    }
    PostMessageW(g.hwnd, WM_APP_EXIT, kind, 0);
    return 0;
}

static void start_script(int kind, const wchar_t *script, const wchar_t *args)
{
    if (demo) {
        g.saw_fail = FALSE;
        CloseHandle(CreateThread(NULL, 0, demo_script, (void *)(intptr_t)kind, 0, NULL));
        return;
    }
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    job.kind = kind;
    _snwprintf(
        job.cmd, 2048,
        L"\"%s\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -NonInteractive -ExecutionPolicy Bypass "
        L"-File \"%s\\%s\" %s",
        sys, g.dir, script, args);
    last_output[0] = 0;
    g.saw_fail = FALSE;
    CloseHandle(CreateThread(NULL, 0, run_script, NULL, 0, NULL));
}

/* ---------- the probe's JSON ---------- */

static const wchar_t *json_find(const wchar_t *obj, const wchar_t *end, const wchar_t *key)
{
    wchar_t pat[64];
    _snwprintf(pat, 64, L"\"%s\":", key);
    size_t n = wcslen(pat);
    for (const wchar_t *p = obj; p + n <= end; p++)
        if (!wcsncmp(p, pat, n))
            return p + n;
    return NULL;
}

static double json_num(const wchar_t *obj, const wchar_t *end, const wchar_t *key)
{
    const wchar_t *p = json_find(obj, end, key);
    return p ? wcstod(p, NULL) : 0;
}

static BOOL json_bool(const wchar_t *obj, const wchar_t *end, const wchar_t *key)
{
    const wchar_t *p = json_find(obj, end, key);
    return p && !wcsncmp(p, L"true", 4);
}

static void json_str(const wchar_t *obj, const wchar_t *end, const wchar_t *key, wchar_t *out, size_t cap)
{
    const wchar_t *p = json_find(obj, end, key);
    size_t n = 0;
    out[0] = 0;
    if (!p || *p != '"')
        return;
    for (p++; p < end && *p != '"' && n + 1 < cap; p++) {
        wchar_t c = *p;
        if (c == '\\' && p + 1 < end) {
            c = *++p;
            if (c == 'u' && p + 4 < end) {
                wchar_t hex[5] = {p[1], p[2], p[3], p[4], 0};
                c = (wchar_t)wcstoul(hex, NULL, 16);
                p += 4;
            } else if (c == 'n') {
                c = ' ';
            }
        }
        out[n++] = c;
    }
    out[n] = 0;
    /* trim the padding some drives report */
    while (n && out[n - 1] == ' ')
        out[--n] = 0;
}

static void parse_probe(const wchar_t *json)
{
    const wchar_t *end = json + wcslen(json);
    g.min_gb = (int)json_num(json, end, L"minGB");
    g.secure = json_bool(json, end, L"secure");
    g.shim = json_bool(json, end, L"shim");
    g.bitlocker = json_bool(json, end, L"bitlocker");
    g.installed = json_bool(json, end, L"installed");
    const wchar_t *p = json_find(json, end, L"places");
    g.nplaces = 0;
    while (p && g.nplaces < MAX_PLACES && (p = wcschr(p, '{')) != NULL) {
        const wchar_t *q = wcschr(p, '}');
        if (!q)
            break;
        struct place *pl = &g.places[g.nplaces++];
        wchar_t letter[8];
        json_str(p, q, L"key", pl->key, 16);
        json_str(p, q, L"letter", letter, 8);
        pl->letter = letter[0];
        json_str(p, q, L"label", pl->label, 64);
        json_str(p, q, L"diskName", pl->disk_name, 96);
        pl->disk = (int)json_num(p, q, L"disk");
        pl->max = (int)json_num(p, q, L"max");
        pl->disk_gb = json_num(p, q, L"diskGB");
        pl->total_gb = json_num(p, q, L"totalGB");
        pl->free_gb = json_num(p, q, L"freeGB");
        pl->system = json_bool(p, q, L"system");
        p = q + 1;
    }
    g.sel = 0;
    for (int i = 0; i < g.nplaces; i++)
        if (g.places[i].system)
            g.sel = i;
}

static void default_size(void)
{
    if (!g.nplaces)
        return;
    int max = g.places[g.sel].max, want = 64;
    if (want > max / 2)
        want = max / 2;
    if (want < 32)
        want = 32;
    if (want < g.min_gb)
        want = g.min_gb;
    if (want > max)
        want = max;
    g.size_gb = want;
}

static void on_line(int kind, wchar_t *line)
{
    if (!wcsncmp(line, L"@@PROBE ", 8)) {
        parse_probe(line + 8);
        default_size();
        g.size_shown = (float)g.size_gb;
    } else if (!wcsncmp(line, L"@@FAIL ", 7)) {
        wcsncpy(g.error, line + 7, 1023);
        g.saw_fail = TRUE;
    } else if (!wcsncmp(line, L"@@STEP ", 7)) {
        static const wchar_t *const install_steps[] = {L"space", L"copy", L"efi", L"boot"};
        static const wchar_t *const remove_steps[] = {L"boot", L"efi", L"space"};
        const wchar_t *const *names = kind == RUN_REMOVE ? remove_steps : install_steps;
        int count = kind == RUN_REMOVE ? 3 : 4;
        for (int i = 0; i < count; i++)
            if (!wcscmp(line + 7, names[i]))
                g.step = i, g.steps_done = i;
    } else if (!wcsncmp(line, L"@@PCT ", 6)) {
        g.pct = _wtoi(line + 6);
    } else if (wcsncmp(line, L"@@", 2)) {
        /* keep every visible line (PowerShell errors span several, some only spaces) */
        const wchar_t *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        size_t have = wcslen(last_output), room = sizeof(last_output) / sizeof(last_output[0]) - 1;
        if (*p && *p != '+' && *p != '~' && have + 3 < room) {
            if (have)
                wcscat(last_output, L" / "), have += 3;
            wcsncat(last_output, p, room - have);
        }
    }
    SetEvent(g.wake);
}

static void fill_error(DWORD code)
{
    if (last_output[0])
        _snwprintf(g.error, 1024, L"%s (code %lu)", last_output, code);
    else
        _snwprintf(g.error, 1024, L"%s (code %lu)", T[S_ERR_GENERIC], code);
    g.error[1023] = 0;
}

static void on_exit(int kind, DWORD code)
{
    g.busy = FALSE;
    if (kind == RUN_PROBE) {
        g.probe = code == 0 ? 1 : 2;
        if (code != 0 && !g.error[0])
            fill_error(code);
        SetEvent(g.wake);
        return;
    }
    if (code == 0 && !g.saw_fail) {
        g.steps_done = kind == RUN_REMOVE ? 3 : 4;
        go(kind == RUN_REMOVE ? P_REMOVED : P_DONE, 1);
    } else {
        if (!g.error[0])
            fill_error(code);
        go(P_ERROR, 1);
    }
}

/* ---------- input ---------- */

static int hit_at(int x, int y)
{
    for (int i = g.nhits - 1; i >= 0; i--)
        if (x >= g.hits[i].x0 && x < g.hits[i].x1 && y >= g.hits[i].y0 && y < g.hits[i].y1)
            return g.hits[i].id;
    return ID_NONE;
}

static void slider_to(int x)
{
    if (!g.nplaces)
        return;
    struct place *p = &g.places[g.sel];
    float bx = LX(CX), bw = CW * g.s;
    double total = p->letter ? p->total_gb : p->free_gb;
    /* the knob marks where SynthOS starts, so the size grows toward the left */
    double gb = (1 - (x - bx) / bw) * total;
    int v = (int)lround(gb);
    if (v < g.min_gb)
        v = g.min_gb;
    if (v > p->max)
        v = p->max;
    g.size_gb = v;
}

static void restart_pc(void)
{
    wchar_t cmd[MAX_PATH + 32], sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    _snwprintf(cmd, MAX_PATH + 32, L"\"%s\\shutdown.exe\" /r /t 0", sys);
    STARTUPINFOW si = {0};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
}

static void close_app(void)
{
    if (g.busy && g.page != P_WELCOME) {
        g.shake_t0 = now_s();
        SetEvent(g.wake);
        return;
    }
    if (!g.closing) {
        g.closing = TRUE;
        g.close_t0 = now_s();
        SetEvent(g.wake);
    }
}

static void begin_install(void)
{
    wchar_t args[128];
    _snwprintf(args, 128, L"-Gui -Target %s -SizeGB %d", g.places[g.sel].key, g.size_gb);
    g.busy = TRUE, g.step = 0, g.steps_done = 0, g.pct = 0, g.pct_shown = 0, g.error[0] = 0;
    start_script(RUN_INSTALL, L"install.ps1", args);
    go(P_INSTALL, 1);
}

static void click(int id)
{
    if (id == ID_CLOSE) {
        close_app();
        return;
    }
    if (id == ID_MIN) {
        ShowWindow(g.hwnd, SW_MINIMIZE);
        return;
    }
    if (id >= ID_PLACE0 && id < ID_PLACE0 + MAX_PLACES) {
        g.sel = id - ID_PLACE0;
        default_size();
        SetEvent(g.wake);
        return;
    }
    switch (g.page) {
    case P_WELCOME:
        if (id == ID_PRIMARY) {
            if (g.probe == 2) {
                go(P_ERROR, 1);
            } else if (!g.nplaces) {
                _snwprintf(g.error, 1024, T[S_NOSPACE], g.min_gb);
                go(P_ERROR, 1);
            } else {
                go(P_PLACE, 1);
            }
        } else if (id == ID_SECONDARY) {
            go(P_REMOVE, 1);
        }
        break;
    case P_PLACE:
        if (id == ID_PRIMARY)
            go(P_REVIEW, 1);
        else if (id == ID_SECONDARY)
            go(P_WELCOME, -1);
        break;
    case P_REVIEW:
        if (id == ID_PRIMARY)
            begin_install();
        else if (id == ID_SECONDARY)
            go(P_PLACE, -1);
        break;
    case P_DONE:
        if (id == ID_PRIMARY && !demo)
            restart_pc();
        close_app();
        break;
    case P_REMOVE:
        if (id == ID_PRIMARY) {
            g.busy = TRUE, g.step = 0, g.steps_done = 0, g.error[0] = 0;
            start_script(RUN_REMOVE, L"uninstall.ps1", L"-Gui");
            go(P_REMOVING, 1);
        } else if (id == ID_SECONDARY) {
            go(P_WELCOME, -1);
        }
        break;
    case P_ERROR:
    case P_REMOVED:
        if (id == ID_PRIMARY)
            close_app();
        break;
    }
}

static void key(WPARAM k)
{
    if (k == VK_RETURN) {
        click(ID_PRIMARY);
    } else if (k == VK_ESCAPE) {
        if (g.page == P_PLACE || g.page == P_REVIEW || g.page == P_REMOVE)
            click(ID_SECONDARY);
        else
            close_app();
    } else if (g.page == P_PLACE && g.nplaces) {
        int max = g.places[g.sel].max;
        if (k == VK_LEFT && g.size_gb < max)
            g.size_gb++;
        else if (k == VK_RIGHT && g.size_gb > g.min_gb)
            g.size_gb--;
        else if (k == VK_UP && g.sel > 0)
            g.sel--, default_size();
        else if (k == VK_DOWN && g.sel + 1 < g.nplaces && g.sel + 1 < 3)
            g.sel++, default_size();
        SetEvent(g.wake);
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_APP_FRAME:
        InterlockedExchange(&g.frame_pending, 0);
        render();
        return 0;
    case WM_APP_LINE:
        on_line((int)w, (wchar_t *)l);
        free((void *)l);
        return 0;
    case WM_APP_EXIT:
        on_exit((int)w, (DWORD)l);
        return 0;
    case WM_APP_UNPACKED:
        g.unpacked = (BOOL)w;
        if (!w) {
            /* not packed: the files sit next to the program (the zip) */
            GetModuleFileNameW(NULL, g.dir, MAX_PATH);
            wchar_t *slash = wcsrchr(g.dir, '\\');
            if (slash)
                *slash = 0;
        }
        start_script(RUN_PROBE, L"install.ps1", L"-Probe");
        return 0;
    case WM_NCHITTEST: {
        POINT pt = {(short)LOWORD(l), (short)HIWORD(l)};
        ScreenToClient(h, &pt);
        if (pt.x < g.ox || pt.y < g.oy || pt.x >= g.ox + g.cw || pt.y >= g.oy + g.ch)
            return HTTRANSPARENT;
        return hit_at(pt.x, pt.y) == ID_NONE ? HTCAPTION : HTCLIENT;
    }
    case WM_MOUSEMOVE: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), id = hit_at(x, y);
        if (g.dragging) {
            slider_to(x);
            id = ID_SLIDER;
        }
        if (id != g.hot) {
            g.hot = id;
            SetCursor(LoadCursorW(NULL, id ? IDC_HAND : IDC_ARROW));
        }
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, h, HOVER_DEFAULT};
        TrackMouseEvent(&tme);
        SetEvent(g.wake);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            SetCursor(LoadCursorW(NULL, g.hot ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSELEAVE:
        if (!g.dragging)
            g.hot = ID_NONE;
        SetEvent(g.wake);
        return 0;
    case WM_LBUTTONDOWN:
        g.pressed = hit_at((short)LOWORD(l), (short)HIWORD(l));
        if (g.pressed == ID_SLIDER) {
            g.dragging = TRUE;
            slider_to((short)LOWORD(l));
        }
        SetCapture(h);
        SetEvent(g.wake);
        return 0;
    case WM_LBUTTONUP: {
        int id = hit_at((short)LOWORD(l), (short)HIWORD(l)), was = g.pressed;
        ReleaseCapture();
        g.pressed = ID_NONE;
        if (g.dragging)
            g.dragging = FALSE;
        else if (id == was && id != ID_NONE)
            click(id);
        SetEvent(g.wake);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (g.page == P_PLACE)
            key(GET_WHEEL_DELTA_WPARAM(w) > 0 ? VK_LEFT : VK_RIGHT);
        return 0;
    case WM_KEYDOWN:
        key(w);
        return 0;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)l;
        resize_surface();
        SetWindowPos(h, NULL, r->left, r->top, g.fw, g.fh, SWP_NOZORDER | SWP_NOACTIVATE);
        SetEvent(g.wake);
        return 0;
    }
    case WM_ACTIVATE:
    case WM_SHOWWINDOW:
        SetEvent(g.wake);
        break;
    case WM_CLOSE:
        close_app();
        return 0;
    case WM_DESTROY:
        cleanup_dir();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)prev, (void)show;
    demo = cmd && wcsstr(cmd, L"--demo");
    if (cmd && wcsstr(cmd, L"--en"))
        T = en;
    else if (cmd && wcsstr(cmd, L"--ru"))
        T = ru;
    else if (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN)
        T = ru;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    pick_face();
    HANDLE self = open_self();
    if (self != INVALID_HANDLE_VALUE) {
        each_entry(self, take_wallpaper);
        CloseHandle(self);
    }

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"SynthOSSetup";
    RegisterClassExW(&wc);
    g.hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_APPWINDOW, wc.lpszClassName, T[S_TITLE],
                             WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU, 0, 0, 100, 100, NULL, NULL, inst, NULL);
    resize_surface();
    /* centred on the monitor the cursor is on */
    POINT cur;
    GetCursorPos(&cur);
    MONITORINFO mi = {0};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY), &mi);
    int x = (mi.rcWork.left + mi.rcWork.right - g.fw) / 2, y = (mi.rcWork.top + mi.rcWork.bottom - g.fh) / 2;
    SetWindowPos(g.hwnd, NULL, x, y, g.fw, g.fh, SWP_NOZORDER);
    if (GetDpiForWindow(g.hwnd) / 96.0f != g.s) {
        resize_surface();
        SetWindowPos(g.hwnd, NULL, x, y, g.fw, g.fh, SWP_NOZORDER);
    }

    g.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    g.open_t0 = g.page_t0 = now_s() + 0.05;
    g.page = g.prev_page = P_WELCOME;
    render();
    ShowWindow(g.hwnd, SW_SHOW);
    CloseHandle(CreateThread(NULL, 0, pacer, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, unpack, NULL, 0, NULL));
    SetEvent(g.wake);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
