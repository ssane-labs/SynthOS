/* SynthOS Setup: the Windows app that puts SynthOS next to Windows (no USB stick, no firmware settings).
   One file: the system image, the boot files and the install scripts are appended to the program
   (mkwinsetup.py). The window is drawn by the program itself, the way SynthOS draws its own: a photo
   wallpaper, frosted glass, soft shadows and eased animations paced by the display's refresh (DwmFlush). The
   disk work is done by install.ps1 / uninstall.ps1, run hidden in their -Gui mode, which report progress as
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
    HDC mdc, tdc;
    HBITMAP mbmp, tbmp;
    uint32_t *tpx;             /* text mask */
    uint8_t *wall, *wall_blur; /* BG_W x BG_H RGB from the payload, or NULL */
    uint32_t *sharp, *blur;    /* scaled to the content size */
    wchar_t dir[MAX_PATH];     /* where the scripts and the image are */
    HANDLE wake;
    volatile LONG frame_pending;
    BOOL animating;
    double now, last;

    int page, prev_page, dir_sign;
    double page_t0;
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

static float ease_spring(float t)
{
    /* a little overshoot, settling at 1 */
    t = clampf(t, 0, 1);
    return 1 - expf(-6.5f * t) * cosf(9.0f * t);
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

static uint32_t mix(uint32_t a, uint32_t b, float t)
{
    int ia = (int)(clampf(t, 0, 1) * 256);
    uint32_t r = (((a >> 16) & 255) * (256 - ia) + ((b >> 16) & 255) * ia) >> 8;
    uint32_t gg = (((a >> 8) & 255) * (256 - ia) + ((b >> 8) & 255) * ia) >> 8;
    uint32_t bb = ((a & 255) * (256 - ia) + (b & 255) * ia) >> 8;
    return r << 16 | gg << 8 | bb;
}

static float sd_rrect(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float in = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

enum { FILL, GRADIENT, STROKE, SHADOW, GLASS };

/* a rounded rectangle in device pixels: filled, a left-to-right gradient, a stroke inside the edge, a soft
   shadow (r2 = blur radius) or frosted glass (the blurred wallpaper under it, tinted with c1 at strength r2)
 */
static void shape(uint32_t *dst, float x, float y, float w, float h, float r, int mode, uint32_t c1,
                  uint32_t c2, float a, float r2)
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
            uint32_t c = c1;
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
            if (cov <= 0)
                continue;
            if (mode == GRADIENT)
                c = mix(c1, c2, (px - x) / w);
            if (mode == GLASS && g.blur) {
                int bx = px - g.ox, by = py - g.oy;
                if (bx >= 0 && by >= 0 && bx < g.cw && by < g.ch)
                    c = mix(g.blur[(size_t)by * g.cw + bx], c1, r2);
            }
            blend(row + px, c, cov * a);
        }
    }
}

/* logical-coordinate versions for page content */
static void rrect(float x, float y, float w, float h, float r, uint32_t c, float a)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, FILL, c, c, a * g_alpha, 0);
}

static void rgrad(float x, float y, float w, float h, float r, uint32_t c1, uint32_t c2, float a)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, GRADIENT, c1, c2, a * g_alpha, 0);
}

static void rstroke(float x, float y, float w, float h, float r, uint32_t c, float a, float lw)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, STROKE, c, c, a * g_alpha, lw * g.s);
}

static void rshadow(float x, float y, float w, float h, float r, uint32_t c, float a, float blur)
{
    shape(g.px, LX(x), LY(y), w * g.s, h * g.s, r * g.s, SHADOW, c, c, a * g_alpha, blur * g.s);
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

/* the SynthOS mark: a sun cut by two waves, in the accent gradient */
static void logo(float cx, float cy, float rad, float a)
{
    cx = LX(cx), cy = LY(cy), rad *= g.s;
    a *= g_alpha;
    int x0 = (int)(cx - rad - 2), x1 = (int)(cx + rad + 3), y0 = (int)(cy - rad - 2),
        y1 = (int)(cy + rad + 3);
    x0 = x0 < clip_x0 ? clip_x0 : x0, y0 = y0 < clip_y0 ? clip_y0 : y0;
    x1 = x1 > clip_x1 ? clip_x1 : x1, y1 = y1 > clip_y1 ? clip_y1 : y1;
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            float qx = px + 0.5f - cx, qy = py + 0.5f - cy;
            float cov = clampf(0.5f - (sqrtf(qx * qx + qy * qy) - rad), 0, 1);
            if (cov <= 0)
                continue;
            float u = qx / rad, v = qy / rad;
            for (int k = 0; k < 2; k++) {
                float mid = 0.18f + 0.36f * k + 0.07f * sinf(u * 3.2f + 0.6f + k * 1.3f);
                float half = 0.075f - 0.01f * k;
                float dist = fabsf(v - mid) * rad - half * rad;
                cov *= clampf(dist + 0.5f, 0, 1);
            }
            if (cov <= 0)
                continue;
            float t = clampf((v + 1) / 2, 0, 1);
            uint32_t c = t < 0.5f ? mix(0xffd3a5, 0xf08bc8, t * 2) : mix(0xf08bc8, 0x8a7cf8, (t - 0.5f) * 2);
            blend(g.px + (size_t)py * g.fw + px, c, cov * a);
        }
}

/* ---------- text ---------- */

static wchar_t face[64] = L"Segoe UI";
static struct {
    int px, weight;
    HFONT font;
} fonts[16];
static int nfonts;

static int CALLBACK font_found(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM p)
{
    (void)lf, (void)tm, (void)type;
    *(BOOL *)p = TRUE;
    return 0;
}

static void pick_face(void)
{
    LOGFONTW lf = {0};
    BOOL found = FALSE;
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy(lf.lfFaceName, L"Segoe UI Variable Text");
    HDC dc = GetDC(NULL);
    EnumFontFamiliesExW(dc, &lf, font_found, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    if (found)
        wcscpy(face, L"Segoe UI Variable Text");
}

static HFONT font(float size, int weight)
{
    int px = (int)lroundf(size * g.s);
    for (int i = 0; i < nfonts; i++)
        if (fonts[i].px == px && fonts[i].weight == weight)
            return fonts[i].font;
    HFONT f = CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
    if (nfonts < 16) {
        fonts[nfonts].px = px, fonts[nfonts].weight = weight, fonts[nfonts].font = f;
        nfonts++;
    }
    return f;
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

/* without a picture: a deep night gradient with a glow on the horizon */
static void make_fallback(uint32_t *dst, int dw, int dh, BOOL blurred)
{
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            float v = (float)y / dh, u = (float)x / dw;
            uint32_t c = mix(0x0b0d24, 0x2a1840, v);
            float glow = expf(-((u - 0.6f) * (u - 0.6f) * 6 + (v - 0.85f) * (v - 0.85f) * 18));
            c = mix(c, 0xd57aa0, glow * 0.55f);
            if (!blurred && ((x * 7919 + y * 104729) % 977) == 0)
                c = mix(c, 0xffffff, 0.7f);
            dst[(size_t)y * dw + x] = c;
        }
}

#define CARD_X 32
#define CARD_Y 52
#define CARD_W 816
#define CARD_H 496

static void build_base(void)
{
    free(g.sharp), free(g.blur);
    g.sharp = malloc((size_t)g.cw * g.ch * 4);
    g.blur = malloc((size_t)g.cw * g.ch * 4);
    if (g.wall && g.wall_blur) {
        scale_image(g.wall, g.sharp, g.cw, g.ch);
        scale_image(g.wall_blur, g.blur, g.cw, g.ch);
    } else {
        make_fallback(g.sharp, g.cw, g.ch, FALSE);
        make_fallback(g.blur, g.cw, g.ch, TRUE);
    }
    uint32_t *saved = g.px;
    g.px = g.base;
    memset(g.base, 0, (size_t)g.fw * g.fh * 4);
    clip_all();
    g_dx = 0, g_alpha = 1;
    float s = g.s, wx = (float)g.ox, wy = (float)g.oy, ww = (float)g.cw, wh = (float)g.ch, wr = 14 * s;
    /* the window's own shadow, then the wallpaper inside its rounded edge */
    shape(g.base, wx, wy + 8 * s, ww, wh, wr, SHADOW, 0, 0, 0.55f, 16 * s);
    for (int y = 0; y < g.ch; y++)
        for (int x = 0; x < g.cw; x++) {
            float d = sd_rrect(x + 0.5f, y + 0.5f, ww / 2, wh / 2, ww / 2, wh / 2, wr);
            float cov = clampf(0.5f - d, 0, 1);
            if (cov <= 0)
                continue;
            uint32_t c = g.sharp[(size_t)y * g.cw + x];
            /* a little darker toward the edges so the glass reads well */
            float u = (float)x / g.cw - 0.5f, v = (float)y / g.ch - 0.5f;
            c = mix(c, 0x000000, 0.18f + 0.5f * (u * u + v * v));
            uint32_t *d32 = g.base + (size_t)(y + g.oy) * g.fw + x + g.ox;
            uint32_t ia = (uint32_t)(cov * 255);
            /* premultiplied */
            uint32_t r = ((c >> 16) & 255) * ia / 255, gg = ((c >> 8) & 255) * ia / 255,
                     b = (c & 255) * ia / 255;
            uint32_t prev = *d32, pa = 255 - ia;
            uint32_t pr = ((prev >> 16) & 255) * pa / 255, pg = ((prev >> 8) & 255) * pa / 255,
                     pb = (prev & 255) * pa / 255, pal = (prev >> 24) * pa / 255;
            *d32 = (b + pb) | (gg + pg) << 8 | (r + pr) << 16 | (ia + pal) << 24;
        }
    /* the glass card */
    shape(g.base, LX(CARD_X), LY(CARD_Y + 10), CARD_W * s, CARD_H * s, 26 * s, SHADOW, 0, 0, 0.45f, 26 * s);
    shape(g.base, LX(CARD_X), LY(CARD_Y), CARD_W * s, CARD_H * s, 26 * s, GLASS, 0x14121f, 0, 1, 0.5f);
    /* light falling on the top of the glass, fading out downward */
    for (int y = (int)LY(CARD_Y); y < (int)LY(CARD_Y + CARD_H * 0.5f); y++) {
        float fall = 0.06f * (1 - (y - LY(CARD_Y)) / (CARD_H * 0.5f * s));
        for (int x = (int)LX(CARD_X); x < (int)LX(CARD_X + CARD_W); x++) {
            float d = sd_rrect(x + 0.5f, y + 0.5f, LX(CARD_X + CARD_W / 2), LY(CARD_Y + CARD_H / 2),
                               CARD_W * s / 2, CARD_H * s / 2, 26 * s);
            blend(g.base + (size_t)y * g.fw + x, 0xffffff, fall * fall * 12 * clampf(0.5f - d, 0, 1));
        }
    }
    shape(g.base, LX(CARD_X), LY(CARD_Y), CARD_W * s, CARD_H * s, 26 * s, STROKE, 0xffffff, 0, 0.14f, 1 * s);
    /* the thin rainbow line along the top of SynthOS windows */
    for (int x = (int)LX(CARD_X + 40); x < (int)LX(CARD_X + CARD_W - 40); x++) {
        float t = (x - LX(CARD_X + 40)) / ((CARD_W - 80) * s);
        uint32_t c = t < 0.33f   ? mix(0x7aa2ff, 0xb18cff, t * 3)
                     : t < 0.66f ? mix(0xb18cff, 0xff8fc7, (t - 0.33f) * 3)
                                 : mix(0xff8fc7, 0xffc58f, (t - 0.66f) * 3);
        float fade = smooth(0, 0.15f, t) * smooth(1, 0.85f, t);
        blend(g.base + (size_t)(int)LY(CARD_Y) * g.fw + x, c, 0.85f * fade);
    }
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
        DeleteObject(g.mbmp), DeleteObject(g.tbmp);
    if (!g.mdc)
        g.mdc = CreateCompatibleDC(NULL), g.tdc = CreateCompatibleDC(NULL);
    g.mbmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.px, NULL, 0);
    g.tbmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.tpx, NULL, 0);
    SelectObject(g.mdc, g.mbmp);
    SelectObject(g.tdc, g.tbmp);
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

enum { B_PRIMARY, B_SECONDARY, B_DANGER };

static void spinner(float cx, float cy, float rad, uint32_t c, float a)
{
    float t = (float)g.now;
    arc(cx, cy, rad, rad * 0.28f, fmodf(t * 5.5f, 6.2831853f), 4.4f, c, a);
    g.animating = TRUE;
}

static void button(int id, float x, float y, float w, float h, const wchar_t *label, int style, BOOL enabled,
                   BOOL busy)
{
    float hv = g.hover[id], press = (g.pressed == id && g.hot == id) ? 1.0f : 0.0f;
    float a = enabled ? 1 : 0.45f, in = press * 1.5f;
    x += in, y += in, w -= 2 * in, h -= 2 * in;
    if (style == B_SECONDARY) {
        rrect(x, y, w, h, h / 2, 0xffffff, (0.09f + 0.07f * hv) * a);
        rstroke(x, y, w, h, h / 2, 0xffffff, (0.14f + 0.1f * hv) * a, 1);
    } else {
        uint32_t c1 = style == B_DANGER ? 0xe5484d : 0x7f6df2, c2 = style == B_DANGER ? 0xf47a5a : 0xd86cc9;
        if (enabled)
            rshadow(x + 4, y + 6, w - 8, h - 4, h / 2, c2, 0.25f + 0.3f * hv, 12);
        rgrad(x, y, w, h, h / 2, mix(c1, 0xffffff, 0.12f * hv), mix(c2, 0xffffff, 0.12f * hv), a);
        rrect(x, y, w, h / 2, h / 2, 0xffffff, 0.08f * a);
        rstroke(x, y, w, h, h / 2, 0xffffff, 0.22f * a, 1);
    }
    if (busy) {
        float tw = text_width(label, 14, 600);
        spinner(x + w / 2 - tw / 2 - 6, y + h / 2, 7, 0xffffff, a);
        text(x + w / 2 - tw / 2 + 8, y + (h - 20) / 2, tw + 4, label, 14, 600, 0xffffff, a, LEFT, FALSE);
    } else {
        text(x, y + (h - 20) / 2, w, label, 14, 600, 0xffffff, a, CENTER, FALSE);
    }
    if (enabled && !busy)
        hit(id, x, y, w, h);
}

/* the row of steps along the top of the card */
static void steps_row(int current)
{
    const wchar_t *names[4] = {T[S_STEP1], T[S_STEP2], T[S_STEP3], T[S_STEP4]};
    float x = CARD_X + 48, y = CARD_Y + 30;
    for (int i = 0; i < 4; i++) {
        float w = text_width(names[i], 12.5f, 600);
        BOOL on = i == current, done = i < current;
        if (on)
            rrect(x - 12, y - 4, w + 24, 26, 13, 0xffffff, 0.12f);
        text(x, y, w + 4, names[i], 12.5f, 600, 0xffffff, on ? 0.95f : done ? 0.6f : 0.35f, LEFT, FALSE);
        x += w + 30;
        if (i < 3)
            circle(x - 15, y + 9, 1.6f, 0xffffff, 0.3f);
    }
}

static void title(float y, const wchar_t *h, const wchar_t *sub)
{
    float x = CARD_X + 48, w = CARD_W - 96;
    text(x, y, w, h, 28, 600, 0xffffff, 1, LEFT, FALSE);
    if (sub)
        text(x, y + 46, w, sub, 14.5f, 400, 0xffffff, 0.62f, LEFT, TRUE);
}

#define BTN_Y (CARD_Y + CARD_H - 40 - 30)
#define BTN_R (CARD_X + CARD_W - 48)

static void buttons(const wchar_t *primary, int style, BOOL enabled, BOOL busy, const wchar_t *secondary)
{
    float pw = fmaxf(150, text_width(primary, 14, 600) + (busy ? 64 : 48));
    button(ID_PRIMARY, BTN_R - pw, BTN_Y, pw, 40, primary, style, enabled, busy);
    if (secondary) {
        float sw = fmaxf(120, text_width(secondary, 14, 600) + 44);
        button(ID_SECONDARY, BTN_R - pw - 12 - sw, BTN_Y, sw, 40, secondary, B_SECONDARY, TRUE, FALSE);
    }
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

/* ---------- pages ---------- */

static void page_welcome(float appear)
{
    float t = ease_spring(appear * 1.1f);
    float lx = CARD_X + 48 + 44, ly = CARD_Y + 150;
    float glow = 0.5f + 0.5f * t;
    rshadow(lx - 44, ly - 44, 88, 88, 44, 0xb07cf0, 0.35f * glow, 30);
    logo(lx, ly, 40 * (0.85f + 0.15f * t), clampf(appear * 2, 0, 1));
    float rise = (1 - ease_out(appear)) * 14;
    text(CARD_X + 48, CARD_Y + 210 + rise, 600, L"SynthOS", 40, 600, 0xffffff, ease_out(appear), LEFT, FALSE);
    text(CARD_X + 48, CARD_Y + 272 + rise * 1.4f, 560, T[S_SUB], 15.5f, 400, 0xffffff,
         0.68f * ease_out(appear - 0.08f), LEFT, TRUE);
    float x = CARD_X + 48, y = CARD_Y + 350 + rise * 1.8f;
    for (int i = 0; i < 3; i++) {
        const wchar_t *f = T[S_F1 + i];
        float w = text_width(f, 13, 600) + 40, a = ease_out(appear * 1.4f - 0.2f - 0.1f * i);
        rrect(x, y, w, 30, 15, 0xffffff, 0.08f * a);
        circle(x + 16, y + 15, 3.5f, i == 0 ? 0x7cd4a0 : i == 1 ? 0xb18cff : 0xff9fcf, a);
        text(x + 26, y + 6, w, f, 13, 600, 0xffffff, 0.85f * a, LEFT, FALSE);
        x += w + 10;
    }
    if (g.installed)
        text(CARD_X + 48, BTN_Y + 10, 360, T[S_INSTALLED], 13, 400, 0xffd39a, 0.85f, LEFT, FALSE);
    BOOL ready = g.probe != 0;
    buttons(ready ? T[S_START] : T[S_CHECKING], B_PRIMARY, ready, !ready, g.installed ? T[S_REMOVE] : NULL);
}

static void drive_icon(float x, float y, BOOL free_space, float a)
{
    rrect(x, y + 4, 34, 24, 6, 0xffffff, 0.18f * a);
    rstroke(x, y + 4, 34, 24, 6, 0xffffff, 0.35f * a, 1);
    if (free_space) {
        line(x + 17, y + 10, x + 17, y + 22, 2, 0xffffff, 0.8f * a);
        line(x + 11, y + 16, x + 23, y + 16, 2, 0xffffff, 0.8f * a);
    } else {
        line(x + 7, y + 21, x + 20, y + 21, 2, 0xffffff, 0.6f * a);
        circle(x + 27, y + 21, 1.8f, 0x7cd4a0, a);
    }
}

static void page_place(float appear)
{
    (void)appear;
    steps_row(1);
    title(CARD_Y + 72, T[S_PLACE_H], T[S_PLACE_SUB]);
    float x = CARD_X + 48, w = CARD_W - 96, y0 = CARD_Y + 138, rowh = 52, gap = 6;
    int n = g.nplaces > 3 ? 3 : g.nplaces;
    /* the selection slides from row to row */
    float target = y0 + g.sel * (rowh + gap);
    if (g.sel_y == 0)
        g.sel_y = target;
    approach(&g.sel_y, target, 16);
    for (int i = 0; i < n; i++) {
        float y = y0 + i * (rowh + gap), hv = g.hover[ID_PLACE0 + i];
        rrect(x, y, w, rowh, 14, 0xffffff, 0.05f + 0.05f * hv);
        hit(ID_PLACE0 + i, x, y, w, rowh);
    }
    if (n) {
        rrect(x, g.sel_y, w, rowh, 14, 0x9d86ff, 0.16f);
        rstroke(x, g.sel_y, w, rowh, 14, 0xb7a4ff, 0.75f, 1.5f);
    }
    for (int i = 0; i < n; i++) {
        struct place *p = &g.places[i];
        float y = y0 + i * (rowh + gap);
        wchar_t head[128], info[256];
        drive_icon(x + 16, y + 10, !p->letter, 1);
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
        text(x + 64, y + 7, w - 200, head, 15, 600, 0xffffff, 0.95f, LEFT, FALSE);
        text(x + 64, y + 28, w - 120, info, 12.5f, 400, 0xffffff, 0.55f, LEFT, FALSE);
        if (p->system)
            text(x + w - 170, y + 17, 120, T[S_SYSTEM], 12, 600, 0xffffff, 0.45f, RIGHT, FALSE);
        /* radio */
        float sel = (float)(i == g.sel);
        circle(x + w - 22, y + rowh / 2, 8, 0xffffff, 0.25f);
        if (sel)
            circle(x + w - 22, y + rowh / 2, 8, 0xb7a4ff, 1),
                circle(x + w - 22, y + rowh / 2, 3.2f, 0xffffff, 1);
    }

    /* size: a slider over a bar showing what the drive holds and what SynthOS takes */
    if (!g.nplaces)
        return;
    struct place *p = &g.places[g.sel];
    float sy = y0 + n * (rowh + gap) + 10;
    wchar_t buf[64];
    approach(&g.size_shown, (float)g.size_gb, 18);
    text(x, sy, 300, T[S_SIZE], 14, 600, 0xffffff, 0.9f, LEFT, FALSE);
    _snwprintf(buf, 64, L"%d %s", (int)lroundf(g.size_shown), T[S_GB]);
    text(x + w - 200, sy - 4, 200, buf, 20, 600, 0xffffff, 1, RIGHT, FALSE);
    float by = sy + 32, bh = 14;
    double total = p->letter ? p->total_gb : p->free_gb;
    if (total <= 0)
        total = 1;
    float used_w = p->letter ? (float)((p->total_gb - p->free_gb) / total) * w : 0;
    float syn_w = (float)(g.size_shown / total) * w;
    rrect(x, by, w, bh, 7, 0xffffff, 0.12f);
    if (used_w > 0)
        rrect(x, by, used_w, bh, 7, 0x9aa4c8, 0.75f);
    if (syn_w > 0)
        rgrad(x + w - syn_w, by, syn_w, bh, 7, 0x7f6df2, 0xd86cc9, 1);
    /* the slider's knob sits on the edge of the SynthOS part */
    float kx = x + w - syn_w, hv = g.hover[ID_SLIDER];
    if (kx < x + 9)
        kx = x + 9;
    rshadow(kx - 10, by + bh / 2 - 10, 20, 20, 10, 0x000000, 0.4f, 6);
    circle(kx, by + bh / 2, 10 + 2 * hv + (g.dragging ? 1.5f : 0), 0xffffff, 1);
    hit(ID_SLIDER, x, by - 12, w, bh + 24);
    float ly = by + bh + 12, lx = x;
    if (p->letter) {
        circle(lx + 5, ly + 8, 4, 0x9aa4c8, 1);
        text(lx + 14, ly, 120, T[S_USED], 12, 400, 0xffffff, 0.6f, LEFT, FALSE);
        lx += 24 + text_width(T[S_USED], 12, 400);
        circle(lx + 5, ly + 8, 4, 0xffffff, 0.3f);
        text(lx + 14, ly, 120, T[S_FREE], 12, 400, 0xffffff, 0.6f, LEFT, FALSE);
        lx += 24 + text_width(T[S_FREE], 12, 400);
    }
    circle(lx + 5, ly + 8, 4, 0xb07cf0, 1);
    text(lx + 14, ly, 120, L"SynthOS", 12, 400, 0xffffff, 0.6f, LEFT, FALSE);
    _snwprintf(buf, 64, L"%d – %d %s", g.min_gb, p->max, T[S_GB]);
    text(x + w - 200, ly, 200, buf, 12, 400, 0xffffff, 0.45f, RIGHT, FALSE);
    buttons(T[S_NEXT], B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

static float row(float y, const wchar_t *k, const wchar_t *v)
{
    float x = CARD_X + 48;
    text(x, y, 150, k, 14, 400, 0xffffff, 0.55f, LEFT, FALSE);
    return text(x + 160, y, CARD_W - 96 - 160, v, 14, 600, 0xffffff, 0.95f, LEFT, TRUE);
}

static void note(float y, const wchar_t *s, uint32_t dot)
{
    float x = CARD_X + 48, w = CARD_W - 96;
    float h = text_height(s, 13, 400, w - 44) + 22;
    rrect(x, y, w, h, 14, 0xffffff, 0.06f);
    circle(x + 18, y + 20, 4, dot, 1);
    text(x + 32, y + 11, w - 44, s, 13, 400, 0xffffff, 0.78f, LEFT, TRUE);
}

static void page_review(float appear)
{
    (void)appear;
    steps_row(2);
    title(CARD_Y + 72, T[S_REVIEW_H], NULL);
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
    float y = CARD_Y + 132;
    y += row(y, T[S_R_WHERE], where) + 12;
    y += row(y, T[S_R_SIZE], size) + 12;
    y += row(y, T[S_R_START], T[S_R_START_V]) + 12;
    y += row(y, T[S_R_WIN], win) + 20;
    if (g.secure) {
        note(y, T[g.shim ? S_SECURE : S_NOSHIM], g.shim ? 0x8fb8ff : 0xffb36b);
        y += text_height(T[g.shim ? S_SECURE : S_NOSHIM], 13, 400, CARD_W - 140) + 32;
    }
    if (g.bitlocker)
        note(y, T[S_BITLOCKER], 0x7cd4a0);
    buttons(T[S_INSTALL], B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

static void step_list(float y, const int *names, int count)
{
    float x = CARD_X + 48;
    for (int i = 0; i < count; i++) {
        float cy = y + i * 40 + 12;
        BOOL done = i < g.steps_done, active = i == g.step && !done && g.busy;
        if (done) {
            circle(x + 12, cy, 12, 0x7cd4a0, 1);
            check(x + 12, cy, 12, 1, 0x0f2a1c, 1);
        } else if (active) {
            circle(x + 12, cy, 12, 0xffffff, 0.08f);
            spinner(x + 12, cy, 8, 0xffffff, 0.95f);
        } else {
            circle(x + 12, cy, 12, 0xffffff, 0.08f);
            circle(x + 12, cy, 3, 0xffffff, 0.3f);
        }
        text(x + 38, cy - 10, 500, T[names[i]], 15, active || done ? 600 : 400, 0xffffff,
             done     ? 0.75f
             : active ? 1
                      : 0.4f,
             LEFT, FALSE);
    }
}

static void progress_bar(float y, float frac)
{
    float x = CARD_X + 48, w = CARD_W - 96, h = 8;
    rrect(x, y, w, h, 4, 0xffffff, 0.12f);
    if (frac > 0) {
        rgrad(x, y, w * frac, h, 4, 0x7f6df2, 0xd86cc9, 1);
        /* a soft light running along the filled part */
        float t = fmodf((float)g.now * 0.7f, 1.4f) - 0.2f;
        float sx = x + w * frac * t;
        clip_x0 = (int)LX(x), clip_x1 = (int)LX(x + w * frac);
        rshadow(sx - 30, y, 60, h, 4, 0xffffff, 0.35f, 10);
        clip_x0 = (int)LX(CARD_X), clip_x1 = (int)LX(CARD_X + CARD_W);
        g.animating = TRUE;
    }
}

static void page_install(float appear)
{
    (void)appear;
    steps_row(3);
    title(CARD_Y + 72, T[S_ING_H], T[S_ING_SUB]);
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
    text(CARD_X + 48, CARD_Y + 150, 300, buf, 34, 600, 0xffffff, 1, LEFT, FALSE);
    progress_bar(CARD_Y + 206, shown);
    step_list(CARD_Y + 240, names, 4);
}

static void big_mark(float appear, BOOL ok)
{
    float cx = CARD_X + 48 + 36, cy = CARD_Y + 120, t = ease_spring(appear * 1.3f);
    /* a ring that bursts out once */
    float burst = ease_out(appear * 1.2f);
    circle(cx, cy, 36 + 30 * burst, ok ? 0x7cd4a0 : 0xff6b6b, 0.18f * (1 - burst));
    circle(cx, cy, 36 * t, ok ? 0x7cd4a0 : 0xff6b6b, 1);
    if (ok) {
        check(cx, cy, 36, clampf(appear * 1.6f - 0.3f, 0, 1), 0x0f2a1c, 1);
    } else {
        line(cx, cy - 15, cx, cy + 4, 6, 0x3a0d0d, clampf(appear * 3 - 0.5f, 0, 1));
        circle(cx, cy + 15, 3.5f, 0x3a0d0d, clampf(appear * 3 - 0.8f, 0, 1));
    }
}

static void page_done(float appear)
{
    big_mark(appear, TRUE);
    float rise = (1 - ease_out(appear - 0.15f)) * 12;
    text(CARD_X + 48, CARD_Y + 186 + rise, 600, T[S_DONE_H], 30, 600, 0xffffff, ease_out(appear - 0.1f), LEFT,
         FALSE);
    text(CARD_X + 48, CARD_Y + 236 + rise, 560, T[S_DONE_SUB], 15, 400, 0xffffff,
         0.68f * ease_out(appear - 0.2f), LEFT, TRUE);
    if (g.secure && g.shim)
        note(CARD_Y + 300 + rise, T[S_SECURE], 0x8fb8ff);
    buttons(T[S_RESTART], B_PRIMARY, TRUE, FALSE, T[S_LATER]);
}

static void page_error(float appear)
{
    big_mark(appear, FALSE);
    text(CARD_X + 48, CARD_Y + 186, 600, T[S_ERR_H], 30, 600, 0xffffff, ease_out(appear - 0.1f), LEFT, FALSE);
    text(CARD_X + 48, CARD_Y + 236, CARD_W - 96, g.error[0] ? g.error : T[S_ERR_GENERIC], 14.5f, 400,
         0xffffff, 0.75f * ease_out(appear - 0.2f), LEFT, TRUE);
    buttons(T[S_CLOSE], B_SECONDARY, TRUE, FALSE, NULL);
}

static void page_remove(float appear)
{
    (void)appear;
    float cx = CARD_X + 48 + 36, cy = CARD_Y + 120;
    circle(cx, cy, 36, 0xff6b6b, 0.18f);
    logo(cx, cy, 24, 0.9f);
    title(CARD_Y + 186, T[S_RM_H], T[S_RM_SUB]);
    buttons(T[S_RM_GO], B_DANGER, TRUE, FALSE, T[S_CANCEL]);
}

static void page_removing(float appear)
{
    (void)appear;
    title(CARD_Y + 72, T[S_RMING_H], T[S_ING_SUB]);
    static const int names[3] = {S_RM_BOOT, S_RM_EFI, S_RM_SPACE};
    step_list(CARD_Y + 160, names, 3);
}

static void page_removed(float appear)
{
    big_mark(appear, TRUE);
    float rise = (1 - ease_out(appear - 0.15f)) * 12;
    text(CARD_X + 48, CARD_Y + 186 + rise, 600, T[S_RMD_H], 30, 600, 0xffffff, ease_out(appear - 0.1f), LEFT,
         FALSE);
    text(CARD_X + 48, CARD_Y + 236 + rise, 560, T[S_RMD_SUB], 15, 400, 0xffffff,
         0.68f * ease_out(appear - 0.2f), LEFT, TRUE);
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

static void window_controls(void)
{
    float hc = g.hover[ID_CLOSE], hm = g.hover[ID_MIN];
    float y = 22;
    circle(24, y, 7, mix(0xffffff, 0xff5f57, hc), 0.28f + 0.72f * hc);
    circle(46, y, 7, mix(0xffffff, 0xffbd2e, hm), 0.28f + 0.72f * hm);
    if (hc > 0.05f)
        line(21, y - 3, 27, y + 3, 1.4f, 0x5a0d0a, hc), line(27, y - 3, 21, y + 3, 1.4f, 0x5a0d0a, hc);
    if (hm > 0.05f)
        line(42.5f, y, 49.5f, y, 1.4f, 0x5a3a00, hm);
    hit(ID_CLOSE, 14, 12, 20, 20);
    hit(ID_MIN, 36, 12, 20, 20);
    text(0, 13, BASE_W, T[S_TITLE], 12.5f, 600, 0xffffff, 0.6f, CENTER, FALSE);
}

static void present(void)
{
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    float open = ease_out((float)((g.now - g.open_t0) / 0.35));
    float fade = open;
    if (g.closing)
        fade *= 1 - ease_out((float)((g.now - g.close_t0) / 0.18));
    bf.SourceConstantAlpha = (BYTE)(255 * clampf(fade, 0, 1));
    SIZE size = {g.fw, g.fh};
    POINT zero = {0, 0};
    UpdateLayeredWindow(g.hwnd, NULL, NULL, &size, g.mdc, &zero, 0, &bf, ULW_ALPHA);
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
        approach(&g.hover[i], (float)(g.hot == i && (g.pressed == ID_NONE || g.pressed == i)), 14);

    window_controls();

    /* the card's content: pages slide and fade into each other */
    clip_x0 = (int)LX(CARD_X), clip_x1 = (int)LX(CARD_X + CARD_W);
    clip_y0 = (int)LY(CARD_Y), clip_y1 = (int)LY(CARD_Y + CARD_H);
    float shake = 0;
    if (g.shake_t0 > 0 && g.now - g.shake_t0 < 0.45) {
        float t = (float)(g.now - g.shake_t0) / 0.45f;
        shake = sinf(t * 28) * 9 * (1 - t);
        g.animating = TRUE;
    }
    float open = (float)((g.now - g.open_t0) / 0.6);
    float t = (float)((g.now - g.page_t0) / 0.42), e = ease_out(t);
    if (t < 1 && g.prev_page != g.page) {
        g.animating = TRUE;
        g_dx = -g.dir_sign * 40 * e + shake, g_alpha = 1 - e;
        draw_page(g.prev_page, 1);
        g_dx = g.dir_sign * 40 * (1 - e) + shake, g_alpha = e;
    } else {
        g_dx = shake, g_alpha = 1;
    }
    float appear = (float)((g.now - g.page_t0) / 0.9);
    if (g.page == P_WELCOME)
        appear = fminf(appear, open);
    if (appear < 1.2f)
        g.animating = TRUE;
    draw_page(g.page, clampf(appear, 0, 1.2f));
    g_dx = 0, g_alpha = 1;
    clip_all();

    if (open < 1)
        g.animating = TRUE;
    if (g.closing) {
        g.animating = TRUE;
        if (g.now - g.close_t0 > 0.2) {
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
    uint8_t **slot = !strcmp(name, "bg/sharp.rgb")  ? &g.wall
                     : !strcmp(name, "bg/blur.rgb") ? &g.wall_blur
                                                    : NULL;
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
static wchar_t last_output[512];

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
    } else if (line[0] && wcsncmp(line, L"@@", 2)) {
        wcsncpy(last_output, line, 511);
    }
    SetEvent(g.wake);
}

static void on_exit(int kind, DWORD code)
{
    g.busy = FALSE;
    if (kind == RUN_PROBE) {
        g.probe = code == 0 ? 1 : 2;
        if (code != 0 && !g.error[0])
            wcsncpy(g.error, last_output[0] ? last_output : T[S_ERR_GENERIC], 1023);
        SetEvent(g.wake);
        return;
    }
    if (code == 0 && !g.saw_fail) {
        g.steps_done = kind == RUN_REMOVE ? 3 : 4;
        go(kind == RUN_REMOVE ? P_REMOVED : P_DONE, 1);
    } else {
        if (!g.error[0])
            wcsncpy(g.error, last_output[0] ? last_output : T[S_ERR_GENERIC], 1023);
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
    float bx = LX(CARD_X + 48), bw = (CARD_W - 96) * g.s;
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
