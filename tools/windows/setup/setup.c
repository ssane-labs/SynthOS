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

#define BASE_W 960
#define BASE_H 680
#define MARGIN 30
#define BG_W 1320
#define BG_H 870
#define WM_APP_FRAME (WM_APP + 1)
#define WM_APP_LINE (WM_APP + 2)
#define WM_APP_EXIT (WM_APP + 3)
#define WM_APP_UNPACKED (WM_APP + 4)
#define WM_APP_EXTRACTED (WM_APP + 5)
#define MAX_DISKS 8
#define MAX_PARTS 48
#define MAX_GAPS 16
#define MAX_OPTS 12
#define MAX_ROWS 4 /* option rows shown at once; the wheel scrolls the rest */
#define NFOLDERS 6

/* ---------- strings ---------- */

enum {
    S_TITLE,
    S_SUB,
    S_F1,
    S_F2,
    S_F3,
    S_START,
    S_CHECKING,
    S_INSTALLED,
    S_MANAGE,
    S_STEP1,
    S_STEP2,
    S_STEP_SET,
    S_STEP3,
    S_STEP4,
    S_STEP_ACTION,
    S_PLACE_H,
    S_PLACE_SUB,
    S_DISK_TAB,
    S_DISK_INFO,
    S_O_SHRINK,
    S_O_SHRINK_D,
    S_O_FREE,
    S_O_FREE_D,
    S_O_REPLACE,
    S_O_REPLACE_D,
    S_O_DISK,
    S_O_DISK_D,
    S_O_NONE,
    S_O_MEASURING,
    S_PART_N,
    S_WINDOWS,
    S_K_EFI,
    S_K_MSR,
    S_K_RECOVERY,
    S_SIZE,
    S_GB,
    S_USED,
    S_FREE,
    S_ERASE_WARN,
    S_BACK,
    S_NEXT,
    S_SET_H,
    S_SET_SUB,
    S_T_REGION,
    S_T_REGION_D,
    S_T_ACCOUNT,
    S_T_THEME,
    S_T_DARK,
    S_T_LIGHT,
    S_T_WALL,
    S_T_WALL_D,
    S_T_BOOK,
    S_T_BOOK_D,
    S_T_FILES,
    S_T_FILES_D,
    S_T_LOCKED,
    S_T_NONE,
    S_FOLDER0,
    S_FOLDER1,
    S_FOLDER2,
    S_FOLDER3,
    S_FOLDER4,
    S_FOLDER5,
    S_BOOT_H,
    S_BOOT_DEF,
    S_BOOT_MENU,
    S_SECONDS,
    S_REVIEW_H,
    S_R_ACTION,
    S_R_WHERE,
    S_R_SIZE,
    S_R_START,
    S_R_START_V,
    S_R_WIN,
    S_R_WIN_SHRINK,
    S_R_WIN_FREE,
    S_R_WIN_ERASE,
    S_R_WIN_DISK,
    S_R_WIN_SAME,
    S_R_TAKES,
    S_R_KEEP,
    S_R_ERASE_ALL,
    S_SECURE,
    S_NOSHIM,
    S_BITLOCKER,
    S_INSTALL,
    S_ERASE_INSTALL,
    S_ING_H,
    S_ING_SUB,
    S_ST_PREP,
    S_ST_LOCK,
    S_ST_SPACE,
    S_ST_COPY,
    S_ST_UPDATE,
    S_ST_EFI,
    S_ST_BOOT,
    S_DONE_H,
    S_DONE_SUB,
    S_UPD_H,
    S_UPD_DONE_H,
    S_UPD_DONE_SUB,
    S_REP_H,
    S_REP_DONE_H,
    S_REP_DONE_SUB,
    S_RESTART,
    S_LATER,
    S_ERR_H,
    S_CLOSE,
    S_NOSPACE,
    S_MAN_H,
    S_MAN_INFO,
    S_MAN_NOBOOT,
    S_M_UPDATE,
    S_M_UPDATE_D,
    S_M_BOOT,
    S_M_BOOT_D,
    S_M_REINSTALL,
    S_M_REINSTALL_D,
    S_M_REMOVE,
    S_M_REMOVE_D,
    S_UPDATE,
    S_REPAIR,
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
    S_ERR_GENERIC,
    S_COUNT
};

static const wchar_t *const ru[S_COUNT] = {
    L"Установка SynthOS",
    L"Новая система рядом с Windows. Без флешки и без настроек BIOS — Windows и ваши файлы остаются на "
    L"месте.",
    L"Windows остаётся",
    L"Выбор системы при включении",
    L"Настройки и файлы переедут сами",
    L"Начать",
    L"Проверяю компьютер…",
    L"SynthOS уже стоит на этом компьютере: его можно обновить, починить или переустановить.",
    L"Обновить или починить",
    L"Начало",
    L"Место",
    L"Настройки",
    L"Проверка",
    L"Установка",
    L"Действие",
    L"Где разместить SynthOS",
    L"Выберите диск и откуда SynthOS возьмёт место.",
    L"Диск %d",
    L"%s  ·  %.0f ГБ  ·  %s",
    L"Уменьшить %s",
    L"Файлы на нём остаются; можно отдать до %d ГБ",
    L"Свободное место  ·  %.0f ГБ",
    L"Ничем не занято, ничего не меняется",
    L"Заменить %s",
    L"Всё на этом разделе сотрётся  ·  %.0f ГБ",
    L"Весь диск",
    L"Всё на этом диске сотрётся  ·  %.0f ГБ",
    L"На этом диске SynthOS не поместится: ему нужно %d ГБ.",
    L"Windows ещё считает, насколько можно уменьшить тома…",
    L"раздел %d",
    L"Windows",
    L"EFI",
    L"служебный",
    L"восстановление",
    L"Размер SynthOS",
    L"ГБ",
    L"Занято",
    L"Свободно",
    L"Всё, что лежит на %s, будет стёрто.",
    L"Назад",
    L"Далее",
    L"Настроить заранее",
    L"При первом запуске SynthOS возьмёт это из Windows. В самой Windows ничего не меняется.",
    L"Язык, раскладки и часовой пояс",
    L"как в Windows",
    L"Имя учётной записи",
    L"Светлое или тёмное оформление",
    L"тёмное, как в Windows",
    L"светлое, как в Windows",
    L"Обои",
    L"картинка рабочего стола Windows",
    L"Закладки",
    L"из Chrome и Edge",
    L"Файлы",
    L"скопируются в те же папки после первого входа",
    L"Диск Windows зашифрован BitLocker: SynthOS не сможет прочитать с него файлы, обои и закладки.",
    L"ничего",
    L"Рабочий стол",
    L"Документы",
    L"Загрузки",
    L"Изображения",
    L"Музыка",
    L"Видео",
    L"Запуск",
    L"Сначала",
    L"Меню",
    L"%d с",
    L"Всё готово",
    L"Действие",
    L"Место",
    L"Размер",
    L"Запуск",
    L"меню SynthOS / Windows, %d с; без выбора — %s",
    L"Windows",
    L"диск %s станет меньше на %d ГБ, файлы не меняются",
    L"не меняется, занимается свободное место",
    L"%s будет стёрт",
    L"диск %d будет стёрт целиком",
    L"не меняется",
    L"Из Windows",
    L"файлы, программы и настройки SynthOS остаются",
    L"всё внутри SynthOS сотрётся",
    L"Secure Boot включён — выключать не нужно. При первом запуске один раз появится синее окно MokManager: "
    L"OK → любая клавиша → Enroll key from disk → SYNTHOS → synthos-key.cer → Continue → Yes → Reboot.",
    L"Secure Boot включён, а в этой сборке нет shim: выключите Secure Boot в настройках UEFI или добавьте "
    L"ключ SYNTHOS\\synthos-key.cer в базу прошивки.",
    L"BitLocker будет приостановлен на две перезагрузки и включится сам.",
    L"Установить",
    L"Стереть и установить",
    L"Установка SynthOS",
    L"Не выключайте компьютер — это займёт пару минут.",
    L"Подготовка файлов",
    L"BitLocker",
    L"Место на диске",
    L"Копирование системы",
    L"Обновление системы",
    L"Загрузчик",
    L"Меню загрузки",
    L"SynthOS установлен",
    L"После перезагрузки откроется SynthOS. При каждом включении будет меню: SynthOS или Windows.",
    L"Обновление SynthOS",
    L"SynthOS обновлён",
    L"Ваши файлы, программы и настройки на месте. Перезагрузите компьютер, чтобы запустить новую версию.",
    L"Починка запуска",
    L"Запуск починен",
    L"При следующем включении снова будет меню SynthOS / Windows.",
    L"Перезагрузить",
    L"Позже",
    L"Не получилось",
    L"Закрыть",
    L"Нигде нет %d ГБ свободного места: освободите место на любом диске или подключите второй диск и "
    L"запустите установку снова.",
    L"SynthOS на этом компьютере",
    L"Диск %d  ·  раздел %d  ·  %.0f ГБ",
    L"Пункта SynthOS нет в меню загрузки — его вернёт «Починить запуск».",
    L"Обновить и починить SynthOS",
    L"Ставит эту версию системы. Файлы, программы и настройки остаются.",
    L"Починить запуск",
    L"Возвращает меню загрузки и файлы загрузчика в разделе EFI.",
    L"Переустановить начисто",
    L"Стирает всё внутри SynthOS и ставит его заново на тот же раздел.",
    L"Удалить SynthOS",
    L"Стирает SynthOS и возвращает место Windows.",
    L"Обновить",
    L"Починить",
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
    L"Сценарий установки завершился с ошибкой.",
};

static const wchar_t *const en[S_COUNT] = {
    L"SynthOS Setup",
    L"A new system next to Windows. No USB stick and no BIOS settings — Windows and your files stay where "
    L"they are.",
    L"Windows stays",
    L"Pick a system at power-on",
    L"Settings and files come along",
    L"Get started",
    L"Checking this PC…",
    L"SynthOS is already on this PC: it can be updated, repaired or installed again.",
    L"Update or repair",
    L"Welcome",
    L"Location",
    L"Settings",
    L"Review",
    L"Install",
    L"Action",
    L"Where should SynthOS go?",
    L"Pick a disk and where SynthOS takes its space from.",
    L"Disk %d",
    L"%s  ·  %.0f GB  ·  %s",
    L"Shrink %s",
    L"Its files stay; up to %d GB can be given",
    L"Free space  ·  %.0f GB",
    L"Not used by anything; nothing changes",
    L"Replace %s",
    L"Everything on this partition is erased  ·  %.0f GB",
    L"The whole disk",
    L"Everything on this disk is erased  ·  %.0f GB",
    L"SynthOS does not fit on this disk: it needs %d GB.",
    L"Windows is still working out how far its volumes can shrink…",
    L"partition %d",
    L"Windows",
    L"EFI",
    L"reserved",
    L"recovery",
    L"Size for SynthOS",
    L"GB",
    L"Used",
    L"Free",
    L"Everything on %s will be erased.",
    L"Back",
    L"Continue",
    L"Set up in advance",
    L"At its first start SynthOS takes these from Windows. Nothing changes in Windows itself.",
    L"Language, keyboards and time zone",
    L"as in Windows",
    L"Account name",
    L"Light or dark look",
    L"dark, as in Windows",
    L"light, as in Windows",
    L"Wallpaper",
    L"the picture on the Windows desktop",
    L"Bookmarks",
    L"from Chrome and Edge",
    L"Files",
    L"copied into the same folders after the first login",
    L"The Windows drive is encrypted with BitLocker: SynthOS cannot read files, the wallpaper or bookmarks "
    L"from it.",
    L"nothing",
    L"Desktop",
    L"Documents",
    L"Downloads",
    L"Pictures",
    L"Music",
    L"Videos",
    L"Startup",
    L"Starts first",
    L"Menu",
    L"%d s",
    L"Ready",
    L"Action",
    L"Location",
    L"Size",
    L"Startup",
    L"a SynthOS / Windows menu, %d s; without a choice — %s",
    L"Windows",
    L"drive %s gets %d GB smaller, its files are not changed",
    L"not changed, free space is used",
    L"%s is erased",
    L"disk %d is erased completely",
    L"not changed",
    L"From Windows",
    L"files, apps and settings of SynthOS stay",
    L"everything inside SynthOS is erased",
    L"Secure Boot is on — leave it on. At the first start a blue MokManager screen appears once: "
    L"OK → any key → Enroll key from disk → SYNTHOS → synthos-key.cer → Continue → Yes → Reboot.",
    L"Secure Boot is on and this build has no shim: turn Secure Boot off in the UEFI settings or add "
    L"SYNTHOS\\synthos-key.cer to the firmware's keys.",
    L"BitLocker is suspended for two restarts and turns itself back on.",
    L"Install",
    L"Erase and install",
    L"Installing SynthOS",
    L"Keep the PC on — this takes a couple of minutes.",
    L"Preparing the files",
    L"BitLocker",
    L"Space on the disk",
    L"Copying the system",
    L"Updating the system",
    L"Boot loader",
    L"Boot menu",
    L"SynthOS is installed",
    L"SynthOS opens after a restart. Every time the PC starts there is a menu: SynthOS or Windows.",
    L"Updating SynthOS",
    L"SynthOS is updated",
    L"Your files, apps and settings are all there. Restart the PC to start the new version.",
    L"Repairing startup",
    L"Startup is repaired",
    L"The SynthOS / Windows menu is back at the next start.",
    L"Restart now",
    L"Later",
    L"Something went wrong",
    L"Close",
    L"No drive has %d GB to spare: free up space on any drive or connect a second disk, then run Setup "
    L"again.",
    L"SynthOS on this PC",
    L"Disk %d  ·  partition %d  ·  %.0f GB",
    L"SynthOS is missing from the boot menu — Repair startup puts it back.",
    L"Update and repair SynthOS",
    L"Puts this version of the system on it. Files, apps and settings stay.",
    L"Repair startup",
    L"Brings back the boot menu and the boot files on the EFI partition.",
    L"Reinstall from scratch",
    L"Erases everything inside SynthOS and sets it up again on the same partition.",
    L"Remove SynthOS",
    L"Erases SynthOS and gives its space back to Windows.",
    L"Update",
    L"Repair",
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
    L"The setup script ended with an error.",
};

static const wchar_t *const *T = en;

/* ---------- state ---------- */

enum {
    P_WELCOME,
    P_PLACE,
    P_SETTINGS,
    P_REVIEW,
    P_INSTALL,
    P_DONE,
    P_ERROR,
    P_MANAGE,
    P_REMOVE,
    P_REMOVING,
    P_REMOVED,
    P_COUNT
};
enum {
    ID_NONE,
    ID_CLOSE,
    ID_MIN,
    ID_PRIMARY,
    ID_SECONDARY,
    ID_SLIDER,
    ID_DISK0,
    ID_OPT0 = ID_DISK0 + MAX_DISKS,
    ID_ACT0 = ID_OPT0 + MAX_OPTS,
    ID_SYN0 = ID_ACT0 + 4,
    ID_CHECK0 = ID_SYN0 + 4,         /* region, account, theme, wallpaper, bookmarks, files */
    ID_FOLDER0 = ID_CHECK0 + 6,      /* the folders of the files row */
    ID_DEF0 = ID_FOLDER0 + NFOLDERS, /* SynthOS / Windows first */
    ID_TIME0 = ID_DEF0 + 2,          /* 3, 5, 10 s */
    ID_MAX = ID_TIME0 + 3
};

/* what a partition is (probe.ps1) */
enum { K_EFI, K_MSR, K_RECOVERY, K_SYNTHOS, K_WINDOWS, K_DATA, K_OTHER };
/* where SynthOS gets its space */
enum { O_SHRINK, O_FREE, O_REPLACE, O_DISK };
/* what is done: a new installation, or one of the actions on an installed SynthOS */
enum { M_NEW, M_UPDATE, M_BOOT, M_REINSTALL, M_REMOVE };
/* what comes over from Windows */
enum { T_REGION, T_ACCOUNT, T_THEME, T_WALL, T_BOOK, T_FILES };

struct disk {
    int n;
    wchar_t name[96], bus[16], style[8];
    double gb;
    BOOL windows, boot, locked;
};

struct part {
    int disk, num, kind, give;
    wchar_t letter, label[64], fs[16];
    double gb, free_gb;
    long long off_mb;
    BOOL encrypted, keep, measured;
};

struct gap {
    int disk;
    long long off_mb;
    double gb;
};

struct option {
    int kind, part, gap, max; /* part, gap: indexes, or -1 */
};

static struct {
    HWND hwnd;
    float s;                    /* device pixels per logical pixel */
    int fw, fh, ox, oy, cw, ch; /* frame size, content origin and size (device) */
    uint32_t *px;               /* frame, premultiplied BGRA */
    uint32_t *base;             /* wallpaper, card and shadows: the part that does not move */
    HDC mdc, adc;
    HBITMAP mbmp, abmp;
    uint32_t *apx;             /* the frame scaled, while the window opens or closes */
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

    /* the payload */
    BOOL unpacked, extracted, pending_install;
    uint64_t image_bytes;

    /* probe */
    int probe; /* 0 running, 1 done, 2 failed */
    BOOL measuring;
    int min_gb;
    BOOL secure, shim, bitlocker, uefi, boot_entry;
    wchar_t user[64], fullname[96], theme[8], profile[64];
    BOOL has_wall, has_book;
    unsigned folders_have; /* bit i: folder i exists */
    struct disk disks[MAX_DISKS];
    struct part parts[MAX_PARTS];
    struct gap gaps[MAX_GAPS];
    int ndisks, nparts, ngaps;
    int syn[4], nsyn, sel_syn; /* installed SynthOS partitions (indexes into parts) */

    /* choices */
    int mode;
    int disk_sel;
    struct option opts[MAX_OPTS];
    int nopts, opt_sel, opt_scroll;
    int size_gb;
    int action; /* on the manage page: M_UPDATE.. */
    BOOL take[6];
    BOOL folder[NFOLDERS];
    BOOL windows_first;
    int menu_s;
    wchar_t error[1024];

    /* install / remove */
    BOOL busy;
    int step; /* index of the running step */
    int steps_done;
    int steps[6], nsteps; /* string ids of the steps shown */
    double pct, pct_shown;
    BOOL saw_fail;
    double done_t0;

    /* input */
    int hot, pressed;
    BOOL dragging;
    float hover[ID_MAX];
    float sel_y; /* the selection highlight, sliding between rows */
    float size_shown;
    struct {
        int id;
        float x0, y0, x1, y1;
    } hits[64];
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

/* ---------- text ----------

   Text is drawn by GDI three times larger than shown and averaged down, so its edges are smooth whatever the
   system's font smoothing is set to, and it can sit on thirds of a pixel while it slides. Each string is
   drawn once into a coverage mask and kept: a frame only blends the masks it needs. */

#define SS 3 /* text is drawn this many times larger, then averaged down */
#define TEXT_CACHE 224

static wchar_t face[64] = L"Segoe UI", display[64] = L"Segoe UI";
static struct {
    int px, weight;
    BOOL display;
    HFONT font;
} fonts[48];
static int nfonts;
static HDC tdc; /* GDI draws the big text here */
static HBITMAP tbmp;
static uint32_t *tpx;
static int tw_, th_; /* its size */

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
    tdc = CreateCompatibleDC(NULL);
}

static void drop_fonts(void)
{
    SelectObject(tdc, GetStockObject(SYSTEM_FONT));
    for (int i = 0; i < nfonts; i++)
        DeleteObject(fonts[i].font);
    nfonts = 0;
}

/* the font at SS times the size in device pixels */
static HFONT font_face(float size, int weight, BOOL big)
{
    int px = (int)lroundf(size * g.s * SS);
    for (int i = 0; i < nfonts; i++)
        if (fonts[i].px == px && fonts[i].weight == weight && fonts[i].display == big)
            return fonts[i].font;
    if (nfonts == (int)(sizeof(fonts) / sizeof(fonts[0])))
        drop_fonts();
    HFONT f = CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, DEFAULT_PITCH, big ? display : face);
    fonts[nfonts].px = px, fonts[nfonts].weight = weight, fonts[nfonts].display = big, fonts[nfonts].font = f;
    nfonts++;
    return f;
}

enum { LEFT = 0, CENTER = 1, RIGHT = 2 };

static UINT dt_flags(int align, BOOL wrap)
{
    return DT_NOPREFIX | (wrap ? DT_WORDBREAK : DT_SINGLELINE | DT_END_ELLIPSIS) |
           (align == CENTER  ? DT_CENTER
            : align == RIGHT ? DT_RIGHT
                             : DT_LEFT);
}

static float text_width_face(const wchar_t *s, float size, int weight, BOOL big)
{
    SIZE sz;
    SelectObject(tdc, font_face(size, weight, big));
    GetTextExtentPoint32W(tdc, s, (int)wcslen(s), &sz);
    return sz.cx / (g.s * SS);
}

static float text_width(const wchar_t *s, float size, int weight)
{
    return text_width_face(s, size, weight, FALSE);
}

/* a string drawn once: its coverage, mw x mh device pixels */
struct mask {
    uint64_t key;
    unsigned used;
    int mw, mh;
    float h; /* the height it takes (logical) */
    uint8_t *m;
};
static struct mask masks[TEXT_CACHE];
static unsigned mask_clock;

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static void drop_masks(void)
{
    for (int i = 0; i < TEXT_CACHE; i++)
        free(masks[i].m), masks[i].m = NULL, masks[i].key = 0;
}

/* GDI's canvas, at least w x h */
static BOOL canvas(int w, int h)
{
    if (w <= tw_ && h <= th_)
        return TRUE;
    w = w > tw_ ? w + 64 : tw_, h = h > th_ ? h + 64 : th_;
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = NULL;
    HBITMAP b = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!b)
        return FALSE;
    SelectObject(tdc, b);
    if (tbmp)
        DeleteObject(tbmp);
    tbmp = b, tpx = bits, tw_ = w, th_ = h;
    return TRUE;
}

/* The mask of a string in a box w logical pixels wide, drawn phase/SS of a pixel to the right. */
static struct mask *text_mask(const wchar_t *s, float size, int weight, BOOL big, float w, int align,
                              BOOL wrap, int phase)
{
    int bw = (int)lroundf(w * g.s * SS);
    int key_i[6] = {(int)lroundf(size * 100), weight, big | align << 1 | wrap << 3 | phase << 4, bw,
                    (int)lroundf(g.s * 1000), 0};
    uint64_t key = fnv(0xcbf29ce484222325ull, key_i, sizeof(key_i));
    key = fnv(key, s, wcslen(s) * sizeof(wchar_t)) | 1;
    struct mask *slot = &masks[0];
    for (int i = 0; i < TEXT_CACHE; i++) {
        if (masks[i].key == key) {
            masks[i].used = ++mask_clock;
            return &masks[i];
        }
        if (masks[i].used < slot->used)
            slot = &masks[i];
    }
    free(slot->m);
    memset(slot, 0, sizeof(*slot));
    SelectObject(tdc, font_face(size, weight, big));
    float h = size * 1.45f;
    if (wrap) {
        RECT rc = {0, 0, bw, 0};
        DrawTextW(tdc, s, -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        h = (rc.bottom - rc.top) / (g.s * SS);
    }
    int mw = (int)ceilf(w * g.s) + 2, mh = (int)ceilf(h * g.s) + 3;
    if (mw < 1 || mh < 1 || mw > 8192 || mh > 4096 || !canvas(mw * SS, mh * SS))
        return NULL;
    for (int y = 0; y < mh * SS; y++)
        memset(tpx + (size_t)y * tw_, 0, (size_t)mw * SS * 4);
    SetTextColor(tdc, RGB(255, 255, 255));
    SetBkMode(tdc, TRANSPARENT);
    RECT rc = {phase, 0, phase + bw, mh * SS};
    DrawTextW(tdc, s, -1, &rc, dt_flags(align, wrap));
    GdiFlush();
    slot->m = malloc((size_t)mw * mh);
    if (!slot->m)
        return NULL;
    for (int y = 0; y < mh; y++)
        for (int x = 0; x < mw; x++) {
            unsigned sum = 0;
            for (int yy = 0; yy < SS; yy++) {
                const uint32_t *p = tpx + (size_t)(y * SS + yy) * tw_ + x * SS;
                for (int xx = 0; xx < SS; xx++)
                    sum += p[xx] & 0xff;
            }
            slot->m[(size_t)y * mw + x] = (uint8_t)(sum / (SS * SS));
        }
    slot->key = key, slot->used = ++mask_clock, slot->mw = mw, slot->mh = mh, slot->h = h;
    return slot;
}

/* the height a text takes in a width (logical) */
static float text_height(const wchar_t *s, float size, int weight, float w)
{
    struct mask *m = text_mask(s, size, weight, FALSE, w, LEFT, TRUE, 0);
    return m ? m->h : size * 1.45f;
}

/* where a box starts in device pixels, and the third of a pixel it is moved by */
static int place_x(float x, int *phase)
{
    float d = LX(x);
    int x0 = (int)floorf(d), p = (int)lroundf((d - x0) * SS);
    if (p >= SS)
        x0++, p = 0;
    *phase = p;
    return x0;
}

static void blit_mask(const struct mask *m, int x0, int y0, uint32_t c, float a)
{
    int cx0 = x0 < clip_x0 ? clip_x0 : x0, cy0 = y0 < clip_y0 ? clip_y0 : y0;
    int cx1 = x0 + m->mw > clip_x1 ? clip_x1 : x0 + m->mw, cy1 = y0 + m->mh > clip_y1 ? clip_y1 : y0 + m->mh;
    float k = a / 255.0f;
    for (int py = cy0; py < cy1; py++) {
        const uint8_t *src = m->m + (size_t)(py - y0) * m->mw - x0;
        uint32_t *dst = g.px + (size_t)py * g.fw;
        for (int px = cx0; px < cx1; px++)
            if (src[px])
                blend(dst + px, c, src[px] * k);
    }
}

/* draws text (wrapped to w when wrap), so it fades and slides like everything else; returns its height */
static float text(float x, float y, float w, const wchar_t *s, float size, int weight, uint32_t c, float a,
                  int align, BOOL wrap)
{
    a *= g_alpha;
    if (!wrap && a <= 0.004f)
        return size * 1.45f;
    int phase, x0 = place_x(x, &phase);
    struct mask *m = text_mask(s, size, weight, FALSE, w, align, wrap, phase);
    if (!m)
        return size * 1.45f;
    if (a > 0.004f)
        blit_mask(m, x0, (int)lroundf(LY(y)), c, a);
    return m->h;
}

/* The SYNTH wordmark: heavy capitals cut by two thin waves, the waves of the SynthOS mark; under the lower
   wave the letters take the accent. */
static void wordmark(float x, float y, float size, float a)
{
    a *= g_alpha;
    if (a <= 0.004f)
        return;
    const wchar_t *s = L"SYNTH";
    float w = text_width_face(s, size, 700, TRUE) + 4;
    int phase, x0 = place_x(x, &phase), y0 = (int)lroundf(LY(y));
    struct mask *mk = text_mask(s, size, 700, TRUE, w, LEFT, FALSE, phase);
    if (!mk)
        return;
    /* the ink's top and bottom (capitals: no descenders), so the waves sit on the letters at any size */
    int top = -1, bottom = -1;
    for (int py = 0; py < mk->mh; py++)
        for (int px = 0; px < mk->mw; px++)
            if (mk->m[(size_t)py * mk->mw + px] > 24) {
                if (top < 0)
                    top = py;
                bottom = py;
                break;
            }
    if (top < 0)
        return;
    float ink_top = (float)(y0 + top), HK = (float)(bottom - top + 1);
    int cx0 = x0 < clip_x0 ? clip_x0 : x0, cy0 = y0 < clip_y0 ? clip_y0 : y0;
    int cx1 = x0 + mk->mw > clip_x1 ? clip_x1 : x0 + mk->mw,
        cy1 = y0 + mk->mh > clip_y1 ? clip_y1 : y0 + mk->mh;
    for (int py = cy0; py < cy1; py++) {
        uint32_t *dst = g.px + (size_t)py * g.fw;
        const uint8_t *src = mk->m + (size_t)(py - y0) * mk->mw - x0;
        float v = (py + 0.5f - ink_top) / HK;
        for (int px = cx0; px < cx1; px++) {
            if (!src[px])
                continue;
            float u = (px - x0) / HK, cov = src[px] / 255.0f, first = 0;
            for (int wv = 0; wv < 2; wv++) {
                float mid = 0.5f + 0.2f * wv + 0.035f * sinf(u * 2.4f + 0.6f + wv * 1.3f);
                float half = 0.034f - 0.006f * wv;
                cov *= clampf((fabsf(v - mid) - half) * HK + 0.5f, 0, 1);
                if (!wv)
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
#define CARD_W 896
#define CARD_H 596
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
        DeleteObject(g.mbmp), DeleteObject(g.abmp);
    if (!g.mdc)
        g.mdc = CreateCompatibleDC(NULL), g.adc = CreateCompatibleDC(NULL);
    g.mbmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.px, NULL, 0);
    g.abmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.apx, NULL, 0);
    SelectObject(g.mdc, g.mbmp);
    SelectObject(g.adc, g.abmp);
    free(g.base);
    g.base = malloc((size_t)g.fw * g.fh * 4);
    drop_fonts();
    drop_masks();
    build_base();
}

/* ---------- widgets ---------- */

static void hit(int id, float x, float y, float w, float h)
{
    if (g_alpha < 0.6f || g.nhits >= (int)(sizeof(g.hits) / sizeof(g.hits[0])))
        return;
    float x0 = LX(x), y0 = LY(y), x1 = LX(x + w), y1 = LY(y + h);
    /* nothing outside the card's content is clickable (rows scrolled away) */
    x0 = fmaxf(x0, (float)clip_x0), y0 = fmaxf(y0, (float)clip_y0);
    x1 = fminf(x1, (float)clip_x1), y1 = fminf(y1, (float)clip_y1);
    if (x1 <= x0 || y1 <= y0)
        return;
    g.hits[g.nhits].id = id;
    g.hits[g.nhits].x0 = x0, g.hits[g.nhits].y0 = y0;
    g.hits[g.nhits].x1 = x1, g.hits[g.nhits].y1 = y1;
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
    static const int fresh[5] = {S_STEP1, S_STEP2, S_STEP_SET, S_STEP3, S_STEP4};
    static const int manage[4] = {S_STEP1, S_STEP_ACTION, S_STEP3, S_STEP4};
    const int *names = g.mode == M_NEW ? fresh : manage;
    int n = g.mode == M_NEW ? 5 : 4;
    if (g.mode == M_REINSTALL) {
        static const int again[5] = {S_STEP1, S_STEP_ACTION, S_STEP_SET, S_STEP3, S_STEP4};
        names = again, n = 5;
    }
    float x = CX, y = CARD_Y + 30;
    for (int i = 0; i < n; i++) {
        BOOL on = names[i] == current;
        const wchar_t *s = T[names[i]];
        float w = text_width(s, 12.5f, on ? 600 : 400);
        text(x, y, w + 4, s, 12.5f, on ? 600 : 400, on ? C_TEXT : C_SECOND, on ? 1 : 0.8f, LEFT, FALSE);
        x += w + 14;
        if (i < n - 1) {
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
enum {
    SYM_WINDOWS,
    SYM_POWER,
    SYM_UNDO,
    SYM_DISK,
    SYM_PLUS,
    SYM_ERASE,
    SYM_ARROW,
    SYM_WRENCH,
    SYM_PERSON,
    SYM_GLOBE,
    SYM_MOON,
    SYM_PICTURE,
    SYM_STAR,
    SYM_FOLDER
};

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
    case SYM_DISK:
        rstroke(cx - 8, cy - 5, 16, 10, 3, 0xffffff, 1, 1.6f);
        circle(cx + 4.5f, cy, 1.4f, 0xffffff, 1);
        break;
    case SYM_PLUS:
        line(cx, cy - 6, cx, cy + 6, 2, 0xffffff, 1);
        line(cx - 6, cy, cx + 6, cy, 2, 0xffffff, 1);
        break;
    case SYM_ERASE:
        line(cx - 5, cy - 5, cx + 5, cy + 5, 2, 0xffffff, 1);
        line(cx + 5, cy - 5, cx - 5, cy + 5, 2, 0xffffff, 1);
        break;
    case SYM_ARROW:
        arc(cx, cy, 6.5f, 1.8f, 0.9f, 4.6f, 0xffffff, 1);
        line(cx + 1.5f, cy - 9, cx + 4.5f, cy - 6.5f, 1.8f, 0xffffff, 1);
        line(cx + 4.5f, cy - 6.5f, cx + 1, cy - 4, 1.8f, 0xffffff, 1);
        break;
    case SYM_WRENCH:
        line(cx - 5.5f, cy + 5.5f, cx + 2, cy - 2, 2.6f, 0xffffff, 1);
        circle(cx + 3.5f, cy - 3.5f, 4, 0xffffff, 1);
        circle(cx + 5, cy - 5, 1.8f, c, 1);
        break;
    case SYM_PERSON:
        circle(cx, cy - 3.5f, 3.2f, 0xffffff, 1);
        rrect(cx - 6, cy + 1.5f, 12, 6.5f, 3.2f, 0xffffff, 1);
        break;
    case SYM_GLOBE:
        rstroke(cx - 7, cy - 7, 14, 14, 7, 0xffffff, 1, 1.5f);
        rstroke(cx - 3, cy - 7, 6, 14, 3, 0xffffff, 1, 1.3f);
        line(cx - 7, cy, cx + 7, cy, 1.3f, 0xffffff, 1);
        break;
    case SYM_MOON:
        circle(cx, cy, 6.5f, 0xffffff, 1);
        circle(cx + 3.5f, cy - 2.5f, 5.5f, c, 1);
        break;
    case SYM_PICTURE:
        rstroke(cx - 7.5f, cy - 6, 15, 12, 2.5f, 0xffffff, 1, 1.5f);
        line(cx - 5, cy + 3, cx - 1.5f, cy - 1, 1.6f, 0xffffff, 1);
        line(cx - 1.5f, cy - 1, cx + 5, cy + 3.5f, 1.6f, 0xffffff, 1);
        circle(cx + 3, cy - 2.5f, 1.4f, 0xffffff, 1);
        break;
    case SYM_STAR:
        rrect(cx - 4.5f, cy - 7, 9, 13, 1.5f, 0xffffff, 1);
        line(cx - 4.5f, cy + 7, cx, cy + 3, 1.4f, c, 1);
        line(cx, cy + 3, cx + 4.5f, cy + 7, 1.4f, c, 1);
        break;
    case SYM_FOLDER:
        rrect(cx - 7.5f, cy - 6, 7, 4, 1.5f, 0xffffff, 1);
        rrect(cx - 7.5f, cy - 4, 15, 10.5f, 2, 0xffffff, 1);
        break;
    }
}

/* a radio of the system's glass: the accent with a white dot when chosen */
static void radio(int id, float cx, float cy, BOOL on)
{
    glass(cx - 8, cy - 8, 16, 16, 8, look_control(on ? C_ACCENT : 0, lift_of(id)));
    if (on)
        circle(cx, cy, 3, 0xffffff, 1);
}

/* a check box of the system's glass */
static void checkbox(int id, float x, float y, BOOL on, BOOL enabled)
{
    float saved = g_alpha;
    if (!enabled)
        g_alpha *= 0.45f;
    glass(x, y, 18, 18, 5, look_control(on ? C_ACCENT : 0, enabled ? lift_of(id) : 0));
    if (on)
        check(x + 9, y + 9, 9, 1, 0xffffff, 1);
    g_alpha = saved;
}

/* a chip that is on or off: a folder of the files row */
static float chip(int id, float x, float y, const wchar_t *label, BOOL on, BOOL enabled)
{
    float w = text_width(label, 13, 500) + 34, saved = g_alpha;
    if (!enabled)
        g_alpha *= 0.45f;
    glass(x, y, w, 28, 14, look_control(on ? C_ACCENT : 0, enabled ? lift_of(id) : 0));
    if (on)
        check(x + 15, y + 14, 8, 1, 0xffffff, 1);
    else
        rstroke(x + 10, y + 9, 10, 10, 5, C_SECOND, 0.7f, 1.3f);
    text(x + 26, y + 4.5f, w - 30, label, 13, 500, on ? 0xffffff : C_TEXT, 1, LEFT, FALSE);
    g_alpha = saved;
    if (enabled)
        hit(id, x, y, w, 28);
    return w;
}

/* a segmented control of glass: the chosen part in the accent */
static void segmented(int id0, float x, float y, const wchar_t *const *labels, int n, int on)
{
    float w = 0, ws[4];
    for (int i = 0; i < n; i++)
        ws[i] = fmaxf(54, text_width(labels[i], 13, 500) + 28), w += ws[i];
    glass(x, y, w + 4, 30, 15, look_control(0, -4));
    float cx = x + 2;
    for (int i = 0; i < n; i++) {
        if (i == on)
            glass(cx, y + 2, ws[i], 26, 13, look_control(C_ACCENT, lift_of(id0 + i)));
        else if (g.hover[id0 + i] > 0.01f)
            rrect(cx, y + 2, ws[i], 26, 13, 0x000000, 0.05f * g.hover[id0 + i]);
        text(cx, y + 6, ws[i], labels[i], 13, 500, i == on ? 0xffffff : C_TEXT, 1, CENTER, FALSE);
        hit(id0 + i, cx, y + 2, ws[i], 26);
        cx += ws[i];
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

/* ---------- what the probe found, and the choices ---------- */

static const wchar_t *const folder_keys[NFOLDERS] = {L"Desktop",  L"Documents", L"Downloads",
                                                     L"Pictures", L"Music",     L"Videos"};

static void part_name(const struct part *p, wchar_t *out, size_t cap)
{
    if (p->letter)
        _snwprintf(out, cap, L"%c:", p->letter);
    else
        _snwprintf(out, cap, T[S_PART_N], p->num);
    out[cap - 1] = 0;
    if (p->label[0]) {
        size_t l = wcslen(out);
        _snwprintf(out + l, cap - l, L"  «%s»", p->label);
        out[cap - 1] = 0;
    }
}

static struct disk *disk_by_n(int n)
{
    for (int i = 0; i < g.ndisks; i++)
        if (g.disks[i].n == n)
            return &g.disks[i];
    return NULL;
}

/* where SynthOS can go on the chosen disk */
static void build_opts(void)
{
    g.nopts = 0;
    if (g.disk_sel < 0 || g.disk_sel >= g.ndisks)
        return;
    struct disk *d = &g.disks[g.disk_sel];
    BOOL gpt = !wcscmp(d->style, L"GPT");
    for (int i = 0; i < g.nparts && g.nopts < MAX_OPTS; i++) {
        struct part *p = &g.parts[i];
        if (p->disk != d->n || !p->letter || wcscmp(p->fs, L"NTFS") || p->give < g.min_gb)
            continue;
        struct option o = {O_SHRINK, i, -1, p->give};
        g.opts[g.nopts++] = o;
    }
    for (int i = 0; i < g.ngaps && g.nopts < MAX_OPTS; i++)
        if (g.gaps[i].disk == d->n && (int)g.gaps[i].gb >= g.min_gb) {
            struct option o = {O_FREE, -1, i, (int)g.gaps[i].gb};
            g.opts[g.nopts++] = o;
        }
    for (int i = 0; i < g.nparts && g.nopts < MAX_OPTS; i++) {
        struct part *p = &g.parts[i];
        if (p->disk != d->n || !gpt || d->locked || p->keep || (p->kind != K_DATA && p->kind != K_OTHER) ||
            (int)p->gb < g.min_gb)
            continue;
        struct option o = {O_REPLACE, i, -1, (int)p->gb};
        g.opts[g.nopts++] = o;
    }
    if (!d->windows && !d->boot && !d->locked && (int)d->gb - 1 >= g.min_gb && g.nopts < MAX_OPTS) {
        struct option o = {O_DISK, -1, -1, (int)d->gb - 1};
        g.opts[g.nopts++] = o;
    }
    g.opt_sel = 0, g.opt_scroll = 0;
}

static void default_size(void)
{
    if (g.opt_sel >= g.nopts)
        return;
    struct option *o = &g.opts[g.opt_sel];
    int max = o->max, want = 64;
    if (o->kind == O_REPLACE) {
        g.size_gb = max;
        return;
    }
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

static void choose_disk(int i)
{
    g.disk_sel = i;
    build_opts();
    default_size();
    g.size_shown = (float)g.size_gb;
}

/* the disk to start with: Windows' own, if SynthOS fits there, else the first one it fits on */
static void pick_disk(void)
{
    int best = -1;
    for (int i = 0; i < g.ndisks; i++) {
        choose_disk(i);
        if (g.nopts && (best < 0 || g.disks[i].windows))
            best = i;
    }
    choose_disk(best < 0 ? 0 : best);
}

static BOOL anywhere(void)
{
    int keep = g.disk_sel;
    BOOL found = FALSE;
    for (int i = 0; i < g.ndisks && !found; i++) {
        g.disk_sel = i;
        build_opts();
        found = g.nopts > 0;
    }
    g.disk_sel = keep;
    build_opts();
    return found;
}

static BOOL destructive(void)
{
    if (g.mode == M_REINSTALL)
        return TRUE;
    if (g.mode != M_NEW || g.opt_sel >= g.nopts)
        return FALSE;
    return g.opts[g.opt_sel].kind == O_REPLACE || g.opts[g.opt_sel].kind == O_DISK;
}

static BOOL can_take(int t)
{
    switch (t) {
    case T_THEME:
        return g.theme[0] != 0;
    case T_WALL:
        return g.has_wall && !g.bitlocker;
    case T_BOOK:
        return g.has_book && !g.bitlocker;
    case T_FILES:
        return g.folders_have && !g.bitlocker;
    default:
        return TRUE;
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
    wordmark(CX - 4, CARD_Y + 60 + rise, 84, a);
    a = enter(appear, 0.08f, &rise);
    text(CX, CARD_Y + 180 + rise, 640, T[S_SUB], 15, 400, C_SECOND, a, LEFT, TRUE);
    a = enter(appear, 0.16f, &rise);
    float y = CARD_Y + 262 + rise, rh = 46;
    float saved = g_alpha;
    g_alpha *= a;
    group(CX, y, 460, rh * 3);
    static const uint32_t colors[3] = {C_ACCENT, C_GREEN, C_ORANGE};
    static const int syms[3] = {SYM_WINDOWS, SYM_POWER, SYM_ARROW};
    for (int i = 0; i < 3; i++) {
        badge(CX + 12, y + i * rh + 10, colors[i], syms[i]);
        text(CX + 50, y + i * rh + 13, 400, T[S_F1 + i], 14, 400, C_TEXT, 1, LEFT, FALSE);
        if (i < 2)
            separator(CX + 50, y + (i + 1) * rh, 410);
    }
    g_alpha = saved;
    BOOL ready = g.probe != 0, installed = ready && g.nsyn > 0;
    if (installed)
        text(CX, BTN_Y - 34, CW, T[S_INSTALLED], 13, 400, 0xc26a00, 1, LEFT, FALSE);
    buttons(!ready ? T[S_CHECKING] : installed ? T[S_MANAGE] : T[S_START], B_PRIMARY, ready, !ready, NULL);
}

static uint32_t kind_color(int kind)
{
    switch (kind) {
    case K_WINDOWS:
        return 0x5856d6;
    case K_DATA:
        return 0x32ade6;
    case K_SYNTHOS:
        return C_GREEN;
    case K_OTHER:
        return 0xa2845e;
    default:
        return 0x8e8e93;
    }
}

/* the chosen disk drawn to scale: its partitions, what is used on them, and where SynthOS would go */
static void disk_map(float x, float y, float w, float h)
{
    struct disk *d = &g.disks[g.disk_sel];
    double total = d->gb > 0 ? d->gb : 1;
    glass(x, y, w, h, 8, look_control(0, -6));
    float ix = x + 2, iw = w - 4, iy = y + 2, ih = h - 4;
    float px0 = -1, pw = 0; /* where SynthOS goes */
    struct option *o = g.opt_sel < g.nopts ? &g.opts[g.opt_sel] : NULL;
    for (int i = 0; i < g.nparts; i++) {
        struct part *p = &g.parts[i];
        if (p->disk != d->n)
            continue;
        float sx = ix + (float)(p->off_mb / 1024.0 / total) * iw, sw = fmaxf(3, (float)(p->gb / total) * iw);
        if (sx + sw > ix + iw)
            sw = ix + iw - sx;
        uint32_t c = kind_color(p->kind);
        rrect(sx + 0.5f, iy, sw - 1, ih, 5, c, 0.38f);
        if (p->gb > 0 && p->free_gb > 0 && p->free_gb < p->gb)
            rrect(sx + 0.5f, iy, fmaxf(2, (float)((p->gb - p->free_gb) / p->gb) * sw - 1), ih, 5, c, 0.9f);
        else if (!p->letter)
            rrect(sx + 0.5f, iy, sw - 1, ih, 5, c, 0.6f);
        if (o && o->part == i) {
            if (o->kind == O_REPLACE)
                px0 = sx, pw = sw;
            else
                pw = (float)(g.size_shown / total) * iw, px0 = sx + sw - pw;
        }
    }
    if (o && o->kind == O_FREE)
        px0 = ix + (float)(g.gaps[o->gap].off_mb / 1024.0 / total) * iw,
        pw = (float)(g.size_shown / total) * iw;
    if (o && o->kind == O_DISK)
        px0 = ix, pw = (float)(g.size_shown / total) * iw;
    if (px0 >= 0) {
        pw = fmaxf(4, pw);
        rrect(px0, iy - 1, pw, ih + 2, 5, 0xffffff, 0.9f);
        rrect(px0 + 1, iy, pw - 2, ih, 4.5f, destructive() ? C_RED : C_ACCENT, 1);
    }
}

/* what the colours of the map mean */
static void map_legend(float x, float y, float w)
{
    struct disk *d = &g.disks[g.disk_sel];
    float lx = x;
    wchar_t buf[128], name[96];
    for (int i = 0; i < g.nparts; i++) {
        struct part *p = &g.parts[i];
        if (p->disk != d->n || p->gb < 1.5)
            continue;
        part_name(p, name, 96);
        _snwprintf(buf, 128, L"%s  %.0f %s", p->kind == K_WINDOWS && !p->letter ? T[S_WINDOWS] : name, p->gb,
                   T[S_GB]);
        float tw = text_width(buf, 12, 400);
        if (lx + 18 + tw > x + w - 110)
            break;
        circle(lx + 5, y + 8.5f, 4, kind_color(p->kind), 0.9f);
        text(lx + 14, y, tw + 4, buf, 12, 400, C_SECOND, 1, LEFT, FALSE);
        lx += 28 + tw;
    }
    circle(lx + 5, y + 8.5f, 4, destructive() ? C_RED : C_ACCENT, 1);
    text(lx + 14, y, 100, L"SynthOS", 12, 600, C_TEXT, 1, LEFT, FALSE);
}

static void option_texts(const struct option *o, wchar_t *head, wchar_t *info, size_t cap)
{
    wchar_t name[96];
    switch (o->kind) {
    case O_SHRINK:
        part_name(&g.parts[o->part], name, 96);
        _snwprintf(head, cap, T[S_O_SHRINK], name);
        _snwprintf(info, cap, T[S_O_SHRINK_D], o->max);
        break;
    case O_FREE:
        _snwprintf(head, cap, T[S_O_FREE], g.gaps[o->gap].gb);
        wcsncpy(info, T[S_O_FREE_D], cap);
        break;
    case O_REPLACE:
        part_name(&g.parts[o->part], name, 96);
        _snwprintf(head, cap, T[S_O_REPLACE], name);
        _snwprintf(info, cap, T[S_O_REPLACE_D], g.parts[o->part].gb);
        break;
    default:
        wcsncpy(head, T[S_O_DISK], cap);
        _snwprintf(info, cap, T[S_O_DISK_D], g.disks[g.disk_sel].gb);
        break;
    }
    head[cap - 1] = info[cap - 1] = 0;
}

/* the size: a slider of the system's glass from the least SynthOS needs to the most this place gives */
static void size_slider(float x, float y, float w, const struct option *o)
{
    wchar_t buf[64];
    text(x, y, 300, T[S_SIZE], 14, 600, C_TEXT, 1, LEFT, FALSE);
    _snwprintf(buf, 64, L"%d %s", (int)lroundf(g.size_shown), T[S_GB]);
    text(x + w - 200, y - 3, 200, buf, 17, 600, C_TEXT, 1, RIGHT, FALSE);
    if (o->kind == O_REPLACE) {
        wchar_t name[96], warn[160];
        part_name(&g.parts[o->part], name, 96);
        _snwprintf(warn, 160, T[S_ERASE_WARN], name);
        circle(x + 5, y + 37, 4, C_RED, 1);
        text(x + 16, y + 28, w - 16, warn, 13, 500, 0xd70015, 1, LEFT, FALSE);
        return;
    }
    float by = y + 30, bh = 8;
    int range = o->max - g.min_gb;
    float f = range > 0 ? clampf((g.size_shown - g.min_gb) / range, 0, 1) : 1;
    glass(x, by, w, bh, bh / 2, look_control(0, -6));
    float kx = x + 13 + (w - 26) * f;
    if (kx - x > 3)
        rrect(x + 1, by + 1, kx - x, bh - 2, (bh - 2) / 2, o->kind == O_DISK ? C_RED : C_ACCENT, 1);
    rshadow(kx - 13, by + bh / 2 - 8, 26, 18, 9, 0x000000, 0.22f, 5);
    glass(kx - 13, by + bh / 2 - 9, 26, 18, 9, look_control(0xffffff, g.dragging ? -10 : 18));
    hit(ID_SLIDER, x, by - 12, w, bh + 24);
    _snwprintf(buf, 64, L"%d %s", g.min_gb, T[S_GB]);
    text(x, by + 14, 120, buf, 12, 400, C_SECOND, 1, LEFT, FALSE);
    _snwprintf(buf, 64, L"%d %s", o->max, T[S_GB]);
    text(x + w - 120, by + 14, 120, buf, 12, 400, C_SECOND, 1, RIGHT, FALSE);
}

static void page_place(float appear)
{
    (void)appear;
    steps_row(S_STEP2);
    title(CARD_Y + 66, T[S_PLACE_H], T[S_PLACE_SUB]);
    float x = CX, w = CW, y = CARD_Y + 144;
    wchar_t buf[192];

    /* the disks */
    float tx = x;
    for (int i = 0; i < g.ndisks; i++) {
        _snwprintf(buf, 192, T[S_DISK_TAB], g.disks[i].n);
        float tw = text_width(buf, 13, 600) + 30;
        BOOL on = i == g.disk_sel;
        glass(tx, y, tw, 30, 15, look_control(on ? C_ACCENT : 0, lift_of(ID_DISK0 + i)));
        text(tx, y + 6, tw, buf, 13, 600, on ? 0xffffff : C_TEXT, 1, CENTER, FALSE);
        hit(ID_DISK0 + i, tx, y, tw, 30);
        tx += tw + 8;
    }
    struct disk *d = &g.disks[g.disk_sel];
    _snwprintf(buf, 192, T[S_DISK_INFO], d->name, d->gb, d->bus);
    if (wcscmp(d->style, L"GPT") && d->style[0]) {
        size_t l = wcslen(buf);
        _snwprintf(buf + l, 192 - l, L"  ·  %s", d->style);
    }
    buf[191] = 0;
    text(tx + 8, y + 6, x + w - tx - 8, buf, 13, 400, C_SECOND, 1, LEFT, FALSE);

    approach(&g.size_shown, (float)g.size_gb, 18);
    disk_map(x, y + 42, w, 26);
    map_legend(x, y + 76, w);

    /* where on it */
    float ly = y + 104, rowh = 50;
    if (!g.nopts) {
        group(x, ly, w, rowh);
        _snwprintf(buf, 192, T[S_O_NONE], g.min_gb);
        text(x + 16, ly + 15, w - 32, buf, 14, 400, C_SECOND, 1, LEFT, FALSE);
        buttons(T[S_NEXT], B_PRIMARY, FALSE, FALSE, T[S_BACK]);
        return;
    }
    int rows = g.nopts < MAX_ROWS ? g.nopts : MAX_ROWS;
    group(x, ly, w, rowh * rows);
    int sx0 = clip_x0, sy0 = clip_y0, sx1 = clip_x1, sy1 = clip_y1;
    clip_y0 = (int)LY(ly), clip_y1 = (int)ceilf(LY(ly + rowh * rows));
    float target = ly + (g.opt_sel - g.opt_scroll) * rowh;
    if (g.sel_y == 0)
        g.sel_y = target;
    approach(&g.sel_y, target, 16);
    rrect(x + 4, g.sel_y + 4, w - 8, rowh - 8, 9, destructive() ? C_RED : C_ACCENT, 0.1f);
    for (int i = 0; i < g.nopts; i++) {
        float ry = ly + (i - g.opt_scroll) * rowh;
        if (ry + rowh <= ly || ry >= ly + rowh * rows)
            continue;
        struct option *o = &g.opts[i];
        wchar_t head[160], info[160];
        option_texts(o, head, info, 160);
        hit(ID_OPT0 + i, x, ry, w, rowh);
        if (g.hover[ID_OPT0 + i] > 0.01f && i != g.opt_sel)
            rrect(x + 4, ry + 4, w - 8, rowh - 8, 9, 0x000000, 0.04f * g.hover[ID_OPT0 + i]);
        static const uint32_t colors[4] = {0x5856d6, C_GREEN, C_ORANGE, C_RED};
        static const int syms[4] = {SYM_DISK, SYM_PLUS, SYM_ERASE, SYM_ERASE};
        badge(x + 14, ry + 12, o->kind == O_SHRINK ? kind_color(g.parts[o->part].kind) : colors[o->kind],
              syms[o->kind]);
        text(x + 54, ry + 7, w - 140, head, 14.5f, 600, C_TEXT, 1, LEFT, FALSE);
        BOOL red = o->kind == O_REPLACE || o->kind == O_DISK;
        text(x + 54, ry + 27, w - 140, info, 12.5f, red ? 500 : 400, red ? 0xd70015 : C_SECOND, 1, LEFT,
             FALSE);
        if (o->kind == O_SHRINK && g.measuring && !g.parts[o->part].measured)
            spinner(x + w - 54, ry + rowh / 2, 6, C_SECOND, 0.7f);
        radio(ID_OPT0 + i, x + w - 24, ry + rowh / 2, i == g.opt_sel);
        if (i < g.nopts - 1)
            separator(x + 54, ry + rowh, w - 54);
    }
    clip_x0 = sx0, clip_y0 = sy0, clip_x1 = sx1, clip_y1 = sy1;
    if (g.nopts > rows) {
        /* a thin scroll bar shows there is more */
        float th = rowh * rows * rows / g.nopts,
              ty = ly + (rowh * rows - th) * g.opt_scroll / (g.nopts - rows);
        rrect(x + w + 5, ty + 4, 3, th - 8, 1.5f, 0x000000, 0.25f);
    }
    size_slider(x, ly + rowh * rows + 16, w, &g.opts[g.opt_sel]);
    buttons(T[S_NEXT], B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

/* the settings that come over from Windows, and how the PC starts */
static void page_settings(float appear)
{
    (void)appear;
    steps_row(S_STEP_SET);
    title(CARD_Y + 66, T[S_SET_H], T[S_SET_SUB]);
    float x = CX, w = CW, y = CARD_Y + 144, rh = 42;
    static const int names[6] = {S_T_REGION, S_T_ACCOUNT, S_T_THEME, S_T_WALL, S_T_BOOK, S_T_FILES};
    static const int syms[6] = {SYM_GLOBE, SYM_PERSON, SYM_MOON, SYM_PICTURE, SYM_STAR, SYM_FOLDER};
    static const uint32_t colors[6] = {0x007aff, 0xff9500, 0x5856d6, 0x34c759, 0xff2d55, 0x32ade6};
    float chips_h = g.bitlocker ? 50 : 44;
    group(x, y, w, rh * 6 + chips_h);
    for (int i = 0; i < 6; i++) {
        float ry = y + i * rh;
        BOOL can = can_take(i), on = can && g.take[i];
        const wchar_t *detail = NULL;
        wchar_t buf[160];
        switch (i) {
        case T_REGION:
            detail = T[S_T_REGION_D];
            break;
        case T_ACCOUNT:
            _snwprintf(buf, 160, L"%s", g.fullname[0] ? g.fullname : g.user);
            buf[159] = 0;
            detail = buf;
            break;
        case T_THEME:
            detail = g.theme[0] == 'd' ? T[S_T_DARK] : g.theme[0] ? T[S_T_LIGHT] : NULL;
            break;
        case T_WALL:
            detail = T[S_T_WALL_D];
            break;
        case T_BOOK:
            detail = T[S_T_BOOK_D];
            break;
        default:
            detail = T[S_T_FILES_D];
            break;
        }
        float saved = g_alpha;
        if (!can)
            g_alpha *= 0.45f;
        badge(x + 14, ry + 8, colors[i], syms[i]);
        float tw = text_width(T[names[i]], 14, 600);
        text(x + 54, ry + 11, tw + 4, T[names[i]], 14, 600, C_TEXT, 1, LEFT, FALSE);
        if (detail)
            text(x + 54 + tw + 12, ry + 12, w - 120 - tw, detail, 13, 400, C_SECOND, 1, LEFT, FALSE);
        g_alpha = saved;
        checkbox(ID_CHECK0 + i, x + w - 34, ry + 12, on, can);
        if (can)
            hit(ID_CHECK0 + i, x, ry, w, rh);
        separator(x + 54, ry + rh, w - 54);
    }
    float cy = y + rh * 6 + 8;
    if (g.bitlocker) {
        circle(x + 20, cy + 9, 4, C_ORANGE, 1);
        text(x + 34, cy, w - 50, T[S_T_LOCKED], 12.5f, 400, C_TEXT, 0.85f, LEFT, TRUE);
    } else {
        float fx = x + 54;
        BOOL files = g.take[T_FILES] && can_take(T_FILES);
        for (int i = 0; i < NFOLDERS; i++) {
            BOOL have = (g.folders_have >> i & 1) != 0;
            fx +=
                chip(ID_FOLDER0 + i, fx, cy, T[S_FOLDER0 + i], have && files && g.folder[i], have && files) +
                8;
        }
    }

    /* how the PC starts */
    float sy = y + rh * 6 + chips_h + 16;
    const wchar_t *first[2] = {L"SynthOS", T[S_WINDOWS]};
    wchar_t secs[3][16];
    const wchar_t *times[3] = {secs[0], secs[1], secs[2]};
    static const int values[3] = {3, 5, 10};
    int on = 0;
    for (int i = 0; i < 3; i++) {
        _snwprintf(secs[i], 16, T[S_SECONDS], values[i]);
        if (g.menu_s == values[i])
            on = i;
    }
    float lw = text_width(T[S_BOOT_DEF], 13.5f, 600);
    text(x, sy + 6, lw + 4, T[S_BOOT_DEF], 13.5f, 600, C_TEXT, 1, LEFT, FALSE);
    segmented(ID_DEF0, x + lw + 14, sy, first, 2, g.windows_first ? 1 : 0);
    float mx = x + w / 2 + 20, mw = text_width(T[S_BOOT_MENU], 13.5f, 600);
    text(mx, sy + 6, mw + 4, T[S_BOOT_MENU], 13.5f, 600, C_TEXT, 1, LEFT, FALSE);
    segmented(ID_TIME0, mx + mw + 14, sy, times, 3, on);
    buttons(T[S_NEXT], B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

/* a row of the review: the name on the left, the value after it, wrapped */
static float review_row(float y, const wchar_t *k, const wchar_t *v, BOOL last, uint32_t c)
{
    float vx = CX + 16 + 170, vw = CW - 32 - 170;
    float h = text_height(v, 14, 400, vw) + 20;
    text(CX + 16, y + 10, 160, k, 14, 400, C_SECOND, 1, LEFT, FALSE);
    text(vx, y + 10, vw, v, 14, 400, c, 1, LEFT, TRUE);
    if (!last)
        separator(CX + 16, y + h, CW - 16);
    return h;
}

static float review_h(const wchar_t *v)
{
    return text_height(v, 14, 400, CW - 32 - 170) + 20;
}

static float note(float y, const wchar_t *s, uint32_t dot)
{
    float h = text_height(s, 13, 400, CW - 52) + 20;
    group(CX, y, CW, h);
    circle(CX + 20, y + 19, 4, dot, 1);
    text(CX + 36, y + 10, CW - 52, s, 13, 400, C_TEXT, 0.85f, LEFT, TRUE);
    return h;
}

static const struct part *chosen_syn(void)
{
    return g.nsyn ? &g.parts[g.syn[g.sel_syn]] : NULL;
}

/* what is taken from Windows, in words */
static void taken(wchar_t *out, size_t cap)
{
    static const int names[5] = {S_T_REGION, S_T_ACCOUNT, S_T_THEME, S_T_WALL, S_T_BOOK};
    out[0] = 0;
    for (int i = 0; i < 5; i++)
        if (g.take[i] && can_take(i)) {
            if (out[0])
                wcsncat(out, L"; ", cap - wcslen(out) - 1);
            wcsncat(out, T[names[i]], cap - wcslen(out) - 1);
        }
    if (g.take[T_FILES] && can_take(T_FILES))
        for (int i = 0; i < NFOLDERS; i++)
            if (g.folder[i] && (g.folders_have >> i & 1)) {
                if (out[0])
                    wcsncat(out, L"; ", cap - wcslen(out) - 1);
                wcsncat(out, T[S_FOLDER0 + i], cap - wcslen(out) - 1);
            }
    if (!out[0])
        wcsncpy(out, T[S_T_NONE], cap - 1), out[cap - 1] = 0;
}

static void page_review(float appear)
{
    (void)appear;
    steps_row(S_STEP3);
    title(CARD_Y + 66, T[S_REVIEW_H], NULL);
    wchar_t action[128], where[256], size[160], win[256], from[512], start[192], name[96];
    const wchar_t *size_key = T[S_R_SIZE], *from_key = T[S_R_TAKES];
    uint32_t win_c = C_TEXT;
    struct disk *d = NULL;
    const struct part *sp = chosen_syn();
    from[0] = 0;
    _snwprintf(start, 192, T[S_R_START_V], g.menu_s, g.windows_first ? T[S_WINDOWS] : L"SynthOS");
    if (g.mode == M_NEW) {
        struct option *o = &g.opts[g.opt_sel];
        d = &g.disks[g.disk_sel];
        wcscpy(action, T[S_TITLE]);
        option_texts(o, where, win, 160);
        size_t l = wcslen(where);
        _snwprintf(where + l, 256 - l, L"  ·  %s", d->name);
        _snwprintf(size, 160, L"%d %s", g.size_gb, T[S_GB]);
        switch (o->kind) {
        case O_SHRINK:
            part_name(&g.parts[o->part], name, 96);
            _snwprintf(win, 256, T[S_R_WIN_SHRINK], name, g.size_gb);
            break;
        case O_FREE:
            wcscpy(win, T[S_R_WIN_FREE]);
            break;
        case O_REPLACE:
            part_name(&g.parts[o->part], name, 96);
            _snwprintf(win, 256, T[S_R_WIN_ERASE], name);
            win_c = 0xd70015;
            break;
        default:
            _snwprintf(win, 256, T[S_R_WIN_DISK], d->n);
            win_c = 0xd70015;
            break;
        }
        taken(from, 512);
    } else {
        static const int acts[4] = {0, S_M_UPDATE, S_M_BOOT, S_M_REINSTALL};
        wcscpy(action, T[acts[g.mode]]);
        if (sp)
            _snwprintf(where, 256, T[S_MAN_INFO], sp->disk, sp->num, sp->gb), d = disk_by_n(sp->disk);
        else
            where[0] = 0;
        if (d) {
            size_t l = wcslen(where);
            _snwprintf(where + l, 256 - l, L"  ·  %s", d->name);
        }
        size_key = L"SynthOS";
        wcscpy(size, T[g.mode == M_REINSTALL ? S_R_ERASE_ALL : S_R_KEEP]);
        wcscpy(win, T[S_R_WIN_SAME]);
        if (g.mode == M_REINSTALL)
            taken(from, 512);
    }
    where[255] = win[255] = 0;
    float y = CARD_Y + 118, h = review_h(action) + review_h(where) + review_h(size) + review_h(win) +
                                review_h(start) + (from[0] ? review_h(from) : 0);
    group(CX, y, CW, h);
    y += review_row(y, T[S_R_ACTION], action, FALSE, C_TEXT);
    y += review_row(y, T[S_R_WHERE], where, FALSE, C_TEXT);
    y += review_row(y, size_key, size, FALSE, g.mode == M_REINSTALL ? 0xd70015 : C_TEXT);
    y += review_row(y, T[S_R_WIN], win, FALSE, win_c);
    if (from[0])
        y += review_row(y, from_key, from, FALSE, C_TEXT);
    y += review_row(y, T[S_R_START], start, TRUE, C_TEXT) + 12;
    if (g.secure && g.mode != M_UPDATE)
        y += note(y, T[g.shim ? S_SECURE : S_NOSHIM], g.shim ? C_ACCENT : C_ORANGE) + 10;
    if (g.bitlocker)
        note(y, T[S_BITLOCKER], C_GREEN);
    if (destructive())
        buttons(T[S_ERASE_INSTALL], B_DANGER, TRUE, FALSE, T[S_BACK]);
    else
        buttons(T[g.mode == M_UPDATE ? S_UPDATE
                  : g.mode == M_BOOT ? S_REPAIR
                                     : S_INSTALL],
                B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

/* SynthOS is already here: update it, repair its start, install it again or remove it */
static void page_manage(float appear)
{
    (void)appear;
    steps_row(S_STEP_ACTION);
    title(CARD_Y + 66, T[S_MAN_H], NULL);
    float x = CX, w = CW, y = CARD_Y + 116;
    wchar_t buf[192];
    float tx = x;
    if (g.nsyn > 1)
        for (int i = 0; i < g.nsyn; i++) {
            const struct part *p = &g.parts[g.syn[i]];
            _snwprintf(buf, 192, T[S_MAN_INFO], p->disk, p->num, p->gb);
            float tw = text_width(buf, 12.5f, 600) + 28;
            BOOL on = i == g.sel_syn;
            glass(tx, y, tw, 28, 14, look_control(on ? C_ACCENT : 0, lift_of(ID_SYN0 + i)));
            text(tx, y + 5, tw, buf, 12.5f, 600, on ? 0xffffff : C_TEXT, 1, CENTER, FALSE);
            hit(ID_SYN0 + i, tx, y, tw, 28);
            tx += tw + 8;
        }
    else if (chosen_syn()) {
        const struct part *p = chosen_syn();
        struct disk *d = disk_by_n(p->disk);
        _snwprintf(buf, 192, T[S_MAN_INFO], p->disk, p->num, p->gb);
        if (d) {
            size_t l = wcslen(buf);
            _snwprintf(buf + l, 192 - l, L"  ·  %s", d->name);
        }
        buf[191] = 0;
        text(x, y + 4, w, buf, 14, 400, C_SECOND, 1, LEFT, FALSE);
    }
    if (!g.boot_entry) {
        circle(x + 5, y + 47, 4, C_ORANGE, 1);
        text(x + 16, y + 38, w - 16, T[S_MAN_NOBOOT], 13, 500, 0xc26a00, 1, LEFT, FALSE);
    }
    float ly = CARD_Y + 186, rowh = 60;
    static const int heads[4] = {S_M_UPDATE, S_M_BOOT, S_M_REINSTALL, S_M_REMOVE};
    static const int syms[4] = {SYM_ARROW, SYM_WRENCH, SYM_UNDO, SYM_ERASE};
    static const uint32_t colors[4] = {C_ACCENT, C_GREEN, C_ORANGE, C_RED};
    group(x, ly, w, rowh * 4);
    float target = ly + (g.action - M_UPDATE) * rowh;
    if (g.sel_y == 0)
        g.sel_y = target;
    approach(&g.sel_y, target, 16);
    rrect(x + 4, g.sel_y + 4, w - 8, rowh - 8, 9, g.action == M_REMOVE ? C_RED : C_ACCENT, 0.1f);
    for (int i = 0; i < 4; i++) {
        float ry = ly + i * rowh;
        hit(ID_ACT0 + i, x, ry, w, rowh);
        if (g.hover[ID_ACT0 + i] > 0.01f && i != g.action - M_UPDATE)
            rrect(x + 4, ry + 4, w - 8, rowh - 8, 9, 0x000000, 0.04f * g.hover[ID_ACT0 + i]);
        badge(x + 14, ry + 17, colors[i], syms[i]);
        text(x + 54, ry + 10, w - 120, T[heads[i]], 14.5f, 600, i == 3 ? 0xd70015 : C_TEXT, 1, LEFT, FALSE);
        text(x + 54, ry + 31, w - 120, T[heads[i] + 1], 12.5f, 400, C_SECOND, 1, LEFT, FALSE);
        radio(ID_ACT0 + i, x + w - 24, ry + rowh / 2, i == g.action - M_UPDATE);
        if (i < 3)
            separator(x + 54, ry + rowh, w - 54);
    }
    buttons(T[S_NEXT], g.action == M_REMOVE ? B_DANGER : B_PRIMARY, TRUE, FALSE, T[S_BACK]);
}

static void step_list(float y, int count)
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
        text(x + 36, cy - 10, 500, T[g.steps[i]], 14, active ? 600 : 400, done || active ? C_TEXT : C_SECOND,
             1, LEFT, FALSE);
        if (i < count - 1)
            separator(x + 36, y + (i + 1) * rh, CW - 52);
    }
}

static float step_weight(int id)
{
    return id == S_ST_COPY || id == S_ST_UPDATE ? 0.7f : id == S_ST_PREP || id == S_ST_SPACE ? 0.1f : 0.05f;
}

static void page_install(float appear)
{
    (void)appear;
    steps_row(S_STEP4);
    title(CARD_Y + 66, T[g.mode == M_UPDATE ? S_UPD_H : g.mode == M_BOOT ? S_REP_H : S_ING_H], T[S_ING_SUB]);
    float total = 0, all = 0;
    for (int i = 0; i < g.nsteps; i++) {
        float wgt = step_weight(g.steps[i]);
        all += wgt;
        BOOL copy = g.steps[i] == S_ST_COPY || g.steps[i] == S_ST_UPDATE;
        total += i < g.steps_done ? wgt : i == g.step ? wgt * (copy ? (float)g.pct / 100 : 0.3f) : 0;
    }
    total = all > 0 ? total / all : 0;
    float shown = (float)g.pct_shown;
    approach(&shown, total, 4);
    g.pct_shown = shown;
    wchar_t buf[16];
    _snwprintf(buf, 16, L"%d%%", (int)(shown * 100 + 0.5f));
    text(CX, CARD_Y + 150, 300, buf, 30, 700, C_TEXT, 1, LEFT, FALSE);
    progress_bar(CARD_Y + 202, shown);
    step_list(CARD_Y + 236, g.nsteps);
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
    text(CX, CARD_Y + 198 + rise, 640, sub, 14.5f, 400, C_SECOND, a, LEFT, TRUE);
}

static void page_done(float appear)
{
    big_mark(appear, TRUE);
    if (g.mode == M_UPDATE)
        result_text(appear, T[S_UPD_DONE_H], T[S_UPD_DONE_SUB]);
    else if (g.mode == M_BOOT)
        result_text(appear, T[S_REP_DONE_H], T[S_REP_DONE_SUB]);
    else
        result_text(appear, T[S_DONE_H], T[S_DONE_SUB]);
    if (g.secure && g.shim && g.mode != M_UPDATE) {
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
    step_list(CARD_Y + 150, g.nsteps);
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
    case P_SETTINGS:
        page_settings(appear);
        break;
    case P_REVIEW:
        page_review(appear);
        break;
    case P_MANAGE:
        page_manage(appear);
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

static BOOL has_scripts, has_shim;
static uint64_t image_at, image_size;

static BOOL find_scripts(HANDLE f, const char *name, uint64_t at, uint64_t size)
{
    (void)f;
    if (!strcmp(name, "install.ps1"))
        has_scripts = TRUE;
    if (!strcmp(name, "EFI/shimx64.efi"))
        has_shim = TRUE;
    if (!strcmp(name, "system.img"))
        image_at = at, image_size = size;
    return TRUE;
}

static BOOL write_entry(HANDLE f, const char *name, uint64_t at, uint64_t size)
{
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
    HANDLE out = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (out == INVALID_HANDLE_VALUE)
        return FALSE;
    uint8_t *buf = malloc(1 << 20);
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)at;
    BOOL ok = buf && SetFilePointerEx(f, pos, NULL, FILE_BEGIN);
    while (size && ok) {
        DWORD n = size > (1 << 20) ? (1 << 20) : (DWORD)size, got = 0, put = 0;
        ok = ReadFile(f, buf, n, &got, NULL) && got == n && WriteFile(out, buf, n, &put, NULL) && put == n;
        size -= n;
    }
    free(buf);
    CloseHandle(out);
    return ok;
}

/* the small files: the scripts and the boot files; the system image comes after */
static BOOL extract_small(HANDLE f, const char *name, uint64_t at, uint64_t size)
{
    if (!strncmp(name, "bg/", 3) || !strcmp(name, "system.img"))
        return TRUE;
    return write_entry(f, name, at, size);
}

/* The scripts and the boot files are written first and the check of the PC starts at once; the system image
   (the big part) follows quietly while the user looks around, and an install waits for it if it must. */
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
        each_entry(f, extract_small);
    } else {
        GetModuleFileNameW(NULL, g.dir, MAX_PATH);
        wchar_t *slash = wcsrchr(g.dir, '\\');
        if (slash)
            *slash = 0;
        wchar_t path[MAX_PATH * 2];
        WIN32_FILE_ATTRIBUTE_DATA fa;
        _snwprintf(path, MAX_PATH * 2, L"%s\\system.img", g.dir);
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa))
            image_size = (uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
        _snwprintf(path, MAX_PATH * 2, L"%s\\EFI\\shimx64.efi", g.dir);
        has_shim = GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    }
    PostMessageW(g.hwnd, WM_APP_UNPACKED, packed, 0);
    BOOL ok = TRUE;
    if (packed && image_size) {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        ok = write_entry(f, "system.img", image_at, image_size);
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    PostMessageW(g.hwnd, WM_APP_EXTRACTED, ok, 0);
    return 0;
}

static void cleanup_dir(void)
{
    if (!g.unpacked || g.busy || !g.dir[0] || !g.extracted)
        return;
    static const wchar_t *const files[] = {L"install.ps1",         L"uninstall.ps1",    L"probe.ps1",
                                           L"system.img",          L"EFI\\grubx64.efi", L"EFI\\KERNEL.BIN",
                                           L"EFI\\shimx64.efi",    L"EFI\\mmx64.efi",   L"EFI\\SHIM.TXT",
                                           L"EFI\\synthos-key.cer"};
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
struct job {
    wchar_t cmd[2048];
    int kind;
};
static wchar_t last_output[1024];

static void post_line(int kind, const char *line)
{
    int wl = MultiByteToWideChar(CP_UTF8, 0, line, -1, NULL, 0);
    wchar_t *w = malloc((size_t)wl * sizeof(wchar_t));
    if (w) {
        MultiByteToWideChar(CP_UTF8, 0, line, -1, w, wl);
        PostMessageW(g.hwnd, WM_APP_LINE, kind, (LPARAM)w);
    }
}

/* runs one script hidden; every line it prints comes to the window, then how it ended */
static DWORD WINAPI run_script(void *arg)
{
    struct job *job = arg;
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
    if (!CreateProcessW(NULL, job->cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, g.dir, &si, &pi)) {
        char msg[160];
        snprintf(msg, 160, "@@FAIL Windows PowerShell did not start (error %lu).", GetLastError());
        post_line(job->kind, msg);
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
                post_line(job->kind, line);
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
    PostMessageW(g.hwnd, WM_APP_EXIT, job->kind, code);
    free(job);
    return 0;
}

/* --demo: made-up answers and a pretend install, to look at every screen without touching a disk */
static BOOL demo, demo_fresh; /* --demo --fresh: as if SynthOS were not installed yet */

static DWORD WINAPI demo_script(void *arg)
{
    int kind = (int)(intptr_t)arg;
    static const char *const probe[] = {
        "@@SYS 1|0|1|anna|Anna Petrova|dark|1|1|Desktop,Documents,Downloads,Pictures,Music|anna",
        "@@DISK 0|Samsung SSD 980 PRO 1TB|931.5|NVMe|GPT|sb",
        "@@PART 0|1|||FAT32|0.1|0|efi|1|0|x",
        "@@PART 0|2||||0.0|0|msr|101|0|x",
        "@@PART 0|3|C|Windows|NTFS|830.2|417.6|windows|117|402|ex",
        "@@PART 0|4||||0.7|0|recovery|850300|0|x",
        "@@PART 0|5||||100|0|synthos|851100|0|",
        "@@DISK 1|WD Blue SN570|465.8|NVMe|GPT|",
        "@@PART 1|1|D|Games|NTFS|300|121.3|data|1|120|",
        "@@PART 1|2|E|Old backup|NTFS|117|3.1|data|307201|2|",
        "@@FREE 1|427009|48.6",
        "@@DISK 2|SanDisk Ultra USB|28.7|USB|MBR|",
        "@@PART 2|1|F|STICK|FAT32|28.7|20.1|data|1|0|",
        "@@BOOT 0",
        "@@READY",
        "@@SHRINK C|388",
        "@@SHRINK D|118",
        "@@SHRINK E|2",
    };
    const char *script[64];
    int n = 0;
    char pct[64][16];
    if (kind == RUN_PROBE) {
        for (size_t i = 0; i < sizeof(probe) / sizeof(probe[0]); i++)
            if (!demo_fresh || !strstr(probe[i], "synthos"))
                script[n++] = probe[i];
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
        Sleep(kind != RUN_PROBE                    ? 260
              : !strcmp(script[i], "@@READY")      ? 300
              : !strncmp(script[i], "@@SHRINK", 8) ? 900
                                                   : 10);
        post_line(kind, script[i]);
    }
    PostMessageW(g.hwnd, WM_APP_EXIT, kind, 0);
    return 0;
}

static void start_script(int kind, const wchar_t *script, const wchar_t *args)
{
    g.saw_fail = FALSE;
    if (demo) {
        CloseHandle(CreateThread(NULL, 0, demo_script, (void *)(intptr_t)kind, 0, NULL));
        return;
    }
    struct job *job = malloc(sizeof(*job));
    if (!job)
        return;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    job->kind = kind;
    _snwprintf(
        job->cmd, 2048,
        L"\"%s\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -NonInteractive -ExecutionPolicy Bypass "
        L"-File \"%s\\%s\" %s",
        sys, g.dir, script, args);
    job->cmd[2047] = 0;
    if (kind != RUN_PROBE)
        last_output[0] = 0;
    CloseHandle(CreateThread(NULL, 0, run_script, job, 0, NULL));
}

/* ---------- what the probe prints ---------- */

/* splits a line at '|' in place */
static int fields(wchar_t *s, wchar_t **out, int max)
{
    int n = 0;
    out[n++] = s;
    for (; *s && n < max; s++)
        if (*s == '|')
            *s = 0, out[n++] = s + 1;
    return n;
}

static void copy_field(wchar_t *dst, const wchar_t *src, size_t cap)
{
    wcsncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
    size_t n = wcslen(dst);
    while (n && dst[n - 1] == ' ')
        dst[--n] = 0;
}

static int kind_of(const wchar_t *s)
{
    static const wchar_t *const kinds[] = {L"efi", L"msr", L"recovery", L"synthos", L"windows", L"data"};
    for (int i = 0; i < 6; i++)
        if (!wcscmp(s, kinds[i]))
            return i;
    return K_OTHER;
}

static void probe_ready(void)
{
    g.probe = 1;
    g.measuring = TRUE;
    g.nsyn = 0;
    for (int i = 0; i < g.nparts && g.nsyn < 4; i++)
        if (g.parts[i].kind == K_SYNTHOS)
            g.syn[g.nsyn++] = i;
    pick_disk();
}

static void parse_probe(wchar_t *line)
{
    wchar_t *f[12];
    if (!wcsncmp(line, L"@@SYS ", 6)) {
        int n = fields(line + 6, f, 12);
        if (n < 10)
            return;
        g.secure = f[0][0] == '1', g.bitlocker = f[1][0] == '1', g.uefi = f[2][0] == '1';
        copy_field(g.user, f[3], 64);
        copy_field(g.fullname, f[4], 96);
        copy_field(g.theme, f[5], 8);
        g.has_wall = f[6][0] == '1', g.has_book = f[7][0] == '1';
        copy_field(g.profile, f[9], 64);
        g.folders_have = 0;
        for (int i = 0; i < NFOLDERS; i++) {
            const wchar_t *p = wcsstr(f[8], folder_keys[i]);
            if (p && (p == f[8] || p[-1] == ',') &&
                (!p[wcslen(folder_keys[i])] || p[wcslen(folder_keys[i])] == ','))
                g.folders_have |= 1u << i;
        }
    } else if (!wcsncmp(line, L"@@DISK ", 7)) {
        if (fields(line + 7, f, 12) < 6 || g.ndisks >= MAX_DISKS)
            return;
        struct disk *d = &g.disks[g.ndisks++];
        d->n = _wtoi(f[0]);
        copy_field(d->name, f[1], 96);
        d->gb = wcstod(f[2], NULL);
        copy_field(d->bus, f[3], 16);
        copy_field(d->style, f[4], 8);
        d->windows = wcschr(f[5], 's') != NULL, d->boot = wcschr(f[5], 'b') != NULL;
        d->locked = wcschr(f[5], 'x') != NULL;
    } else if (!wcsncmp(line, L"@@PART ", 7)) {
        if (fields(line + 7, f, 12) < 11 || g.nparts >= MAX_PARTS)
            return;
        struct part *p = &g.parts[g.nparts++];
        memset(p, 0, sizeof(*p));
        p->disk = _wtoi(f[0]), p->num = _wtoi(f[1]), p->letter = f[2][0];
        copy_field(p->label, f[3], 64);
        copy_field(p->fs, f[4], 16);
        p->gb = wcstod(f[5], NULL), p->free_gb = wcstod(f[6], NULL);
        p->kind = kind_of(f[7]);
        p->off_mb = _wtoi64(f[8]);
        p->give = _wtoi(f[9]);
        p->encrypted = wcschr(f[10], 'e') != NULL, p->keep = wcschr(f[10], 'x') != NULL;
    } else if (!wcsncmp(line, L"@@FREE ", 7)) {
        if (fields(line + 7, f, 12) < 3 || g.ngaps >= MAX_GAPS)
            return;
        struct gap *gp = &g.gaps[g.ngaps++];
        gp->disk = _wtoi(f[0]), gp->off_mb = _wtoi64(f[1]), gp->gb = wcstod(f[2], NULL);
    } else if (!wcsncmp(line, L"@@BOOT ", 7)) {
        g.boot_entry = line[7] == '1';
    } else if (!wcscmp(line, L"@@READY")) {
        probe_ready();
    } else if (!wcsncmp(line, L"@@SHRINK ", 9)) {
        if (fields(line + 9, f, 12) < 2)
            return;
        for (int i = 0; i < g.nparts; i++)
            if (g.parts[i].letter && g.parts[i].letter == f[0][0])
                g.parts[i].give = _wtoi(f[1]), g.parts[i].measured = TRUE;
        /* the options may change; keep the chosen one if it is still there */
        int kind = g.opt_sel < g.nopts ? g.opts[g.opt_sel].kind : -1;
        int part = g.opt_sel < g.nopts ? g.opts[g.opt_sel].part : -1,
            gap = g.opt_sel < g.nopts ? g.opts[g.opt_sel].gap : -1;
        int scroll = g.opt_scroll;
        build_opts();
        for (int i = 0; i < g.nopts; i++)
            if (g.opts[i].kind == kind && g.opts[i].part == part && g.opts[i].gap == gap)
                g.opt_sel = i, g.opt_scroll = scroll;
        if (g.opt_sel - g.opt_scroll >= MAX_ROWS || g.opt_sel < g.opt_scroll)
            g.opt_scroll = g.opt_sel > MAX_ROWS - 1 ? g.opt_sel - (MAX_ROWS - 1) : 0;
        if (g.opt_sel < g.nopts && g.size_gb > g.opts[g.opt_sel].max)
            g.size_gb = g.opts[g.opt_sel].max;
        if (g.opt_sel < g.nopts && (g.opts[g.opt_sel].kind != kind || g.opts[g.opt_sel].part != part))
            default_size();
    }
}

/* the steps the install page shows: the names, and the words the script reports them with */
static const wchar_t *step_keys[6];

static void plan_steps(void)
{
    g.nsteps = 0;
    if (!g.extracted)
        step_keys[g.nsteps] = NULL, g.steps[g.nsteps++] = S_ST_PREP;
    if (g.mode == M_NEW)
        step_keys[g.nsteps] = L"space", g.steps[g.nsteps++] = S_ST_SPACE;
    if (g.mode != M_BOOT)
        step_keys[g.nsteps] = L"copy", g.steps[g.nsteps++] = g.mode == M_UPDATE ? S_ST_UPDATE : S_ST_COPY;
    step_keys[g.nsteps] = L"efi", g.steps[g.nsteps++] = S_ST_EFI;
    step_keys[g.nsteps] = L"boot", g.steps[g.nsteps++] = S_ST_BOOT;
}

static void on_line(int kind, wchar_t *line)
{
    if (kind == RUN_PROBE && !wcsncmp(line, L"@@", 2) && wcsncmp(line, L"@@FAIL ", 7)) {
        parse_probe(line);
    } else if (!wcsncmp(line, L"@@FAIL ", 7)) {
        wcsncpy(g.error, line + 7, 1023);
        g.error[1023] = 0;
        g.saw_fail = TRUE;
    } else if (!wcsncmp(line, L"@@STEP ", 7)) {
        for (int i = 0; i < g.nsteps; i++)
            if (step_keys[i] && !wcscmp(line + 7, step_keys[i]))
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
    if (kind == RUN_PROBE) {
        g.measuring = FALSE;
        for (int i = 0; i < g.nparts; i++)
            g.parts[i].measured = TRUE;
        if (g.probe != 1) {
            g.probe = 2;
            if (!g.error[0])
                fill_error(code);
        }
        SetEvent(g.wake);
        return;
    }
    g.busy = FALSE;
    if (code == 0 && !g.saw_fail) {
        g.steps_done = g.nsteps;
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
    if (g.opt_sel >= g.nopts || g.opts[g.opt_sel].kind == O_REPLACE)
        return;
    int max = g.opts[g.opt_sel].max;
    float bx = LX(CX + 13), bw = (CW - 26) * g.s;
    float f = clampf((x - bx) / bw, 0, 1);
    g.size_gb = (int)lroundf(g.min_gb + f * (max - g.min_gb));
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

/* the script's arguments for what was chosen */
static void run_install(void)
{
    static const wchar_t *const modes[4] = {L"new", L"update", L"boot", L"reinstall"};
    wchar_t target[32] = L"", transfer[256] = L"", args[512];
    if (g.mode == M_NEW) {
        struct option *o = &g.opts[g.opt_sel];
        struct disk *d = &g.disks[g.disk_sel];
        switch (o->kind) {
        case O_SHRINK:
            _snwprintf(target, 32, L"%c", g.parts[o->part].letter);
            break;
        case O_FREE:
            _snwprintf(target, 32, L"FREE%d@%lld", d->n, g.gaps[o->gap].off_mb);
            break;
        case O_REPLACE:
            _snwprintf(target, 32, L"PART%d.%d", d->n, g.parts[o->part].num);
            break;
        default:
            _snwprintf(target, 32, L"DISK%d", d->n);
            break;
        }
    } else if (g.nsyn) {
        const struct part *p = &g.parts[g.syn[g.sel_syn]];
        _snwprintf(target, 32, L"SYN%d.%d", p->disk, p->num);
    }
    static const wchar_t *const items[5] = {L"region", L"account", L"theme", L"wallpaper", L"bookmarks"};
    for (int i = 0; i < 5; i++)
        if (g.take[i] && can_take(i))
            wcscat(transfer, transfer[0] ? L"," : L""), wcscat(transfer, items[i]);
    if (g.take[T_FILES] && can_take(T_FILES))
        for (int i = 0; i < NFOLDERS; i++)
            if (g.folder[i] && (g.folders_have >> i & 1))
                wcscat(transfer, transfer[0] ? L"," : L""), wcscat(transfer, folder_keys[i]);
    if (!transfer[0] || (g.mode != M_NEW && g.mode != M_REINSTALL))
        wcscpy(transfer, L"none");
    _snwprintf(args, 512, L"-Gui -Mode %s -Target %s -SizeGB %d -Transfer %s -Default %s -Timeout %d",
               modes[g.mode], target[0] ? target : L"\"\"", g.mode == M_NEW ? g.size_gb : 0, transfer,
               g.windows_first ? L"windows" : L"synthos", g.menu_s);
    args[511] = 0;
    if (g.nsteps && g.steps[0] == S_ST_PREP)
        g.steps_done = 1, g.step = 1;
    start_script(RUN_INSTALL, L"install.ps1", args);
}

static void begin_install(void)
{
    g.busy = TRUE, g.step = 0, g.steps_done = 0, g.pct = 0, g.pct_shown = 0, g.error[0] = 0;
    plan_steps();
    if (g.extracted || demo)
        run_install();
    else
        g.pending_install = TRUE; /* starts when the system image is written */
    go(P_INSTALL, 1);
}

static void begin_remove(void)
{
    static const int names[3] = {S_RM_BOOT, S_RM_EFI, S_RM_SPACE};
    static const wchar_t *const keys[3] = {L"boot", L"efi", L"space"};
    g.busy = TRUE, g.step = 0, g.steps_done = 0, g.error[0] = 0;
    g.nsteps = 3;
    for (int i = 0; i < 3; i++)
        g.steps[i] = names[i], step_keys[i] = keys[i];
    start_script(RUN_REMOVE, L"uninstall.ps1", L"-Gui");
    go(P_REMOVING, 1);
}

static void pick_option(int i)
{
    if (i < 0 || i >= g.nopts)
        return;
    g.opt_sel = i;
    if (i < g.opt_scroll)
        g.opt_scroll = i;
    if (i >= g.opt_scroll + MAX_ROWS)
        g.opt_scroll = i - MAX_ROWS + 1;
    default_size();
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
    if (id >= ID_DISK0 && id < ID_DISK0 + MAX_DISKS) {
        choose_disk(id - ID_DISK0);
        g.sel_y = 0;
    } else if (id >= ID_OPT0 && id < ID_OPT0 + MAX_OPTS) {
        pick_option(id - ID_OPT0);
    } else if (id >= ID_ACT0 && id < ID_ACT0 + 4) {
        g.action = M_UPDATE + id - ID_ACT0;
    } else if (id >= ID_SYN0 && id < ID_SYN0 + 4) {
        g.sel_syn = id - ID_SYN0;
    } else if (id >= ID_CHECK0 && id < ID_CHECK0 + 6) {
        g.take[id - ID_CHECK0] = !g.take[id - ID_CHECK0];
    } else if (id >= ID_FOLDER0 && id < ID_FOLDER0 + NFOLDERS) {
        g.folder[id - ID_FOLDER0] = !g.folder[id - ID_FOLDER0];
    } else if (id >= ID_DEF0 && id < ID_DEF0 + 2) {
        g.windows_first = id == ID_DEF0 + 1;
    } else if (id >= ID_TIME0 && id < ID_TIME0 + 3) {
        static const int values[3] = {3, 5, 10};
        g.menu_s = values[id - ID_TIME0];
    }
    if (id != ID_PRIMARY && id != ID_SECONDARY) {
        SetEvent(g.wake);
        return;
    }
    BOOL next = id == ID_PRIMARY;
    switch (g.page) {
    case P_WELCOME:
        if (!next) {
            break;
        } else if (g.probe == 2) {
            go(P_ERROR, 1);
        } else if (g.nsyn) {
            g.sel_y = 0;
            go(P_MANAGE, 1);
        } else if (!anywhere()) {
            _snwprintf(g.error, 1024, T[S_NOSPACE], g.min_gb);
            go(P_ERROR, 1);
        } else {
            g.mode = M_NEW, g.sel_y = 0;
            go(P_PLACE, 1);
        }
        break;
    case P_MANAGE:
        if (!next) {
            go(P_WELCOME, -1);
        } else if (g.action == M_REMOVE) {
            go(P_REMOVE, 1);
        } else {
            g.mode = g.action;
            go(g.mode == M_REINSTALL ? P_SETTINGS : P_REVIEW, 1);
        }
        break;
    case P_PLACE:
        if (next && g.nopts)
            go(P_SETTINGS, 1);
        else if (!next)
            go(P_WELCOME, -1);
        break;
    case P_SETTINGS:
        if (next)
            go(P_REVIEW, 1);
        else
            go(g.mode == M_NEW ? P_PLACE : P_MANAGE, -1);
        break;
    case P_REVIEW:
        if (next)
            begin_install();
        else
            go(g.mode == M_NEW || g.mode == M_REINSTALL ? P_SETTINGS : P_MANAGE, -1);
        break;
    case P_DONE:
        if (next && !demo)
            restart_pc();
        close_app();
        break;
    case P_REMOVE:
        if (next) {
            begin_remove();
        } else {
            g.sel_y = 0;
            go(g.nsyn ? P_MANAGE : P_WELCOME, -1);
        }
        break;
    case P_ERROR:
    case P_REMOVED:
        if (next)
            close_app();
        break;
    }
}

static void key(WPARAM k)
{
    if (k == VK_RETURN) {
        click(ID_PRIMARY);
    } else if (k == VK_ESCAPE) {
        if (g.page == P_PLACE || g.page == P_SETTINGS || g.page == P_REVIEW || g.page == P_REMOVE ||
            g.page == P_MANAGE)
            click(ID_SECONDARY);
        else
            close_app();
    } else if (g.page == P_PLACE && g.opt_sel < g.nopts) {
        int max = g.opts[g.opt_sel].max, step = max - g.min_gb > 200 ? 4 : 1;
        if (k == VK_RIGHT && g.opts[g.opt_sel].kind != O_REPLACE)
            g.size_gb = g.size_gb + step > max ? max : g.size_gb + step;
        else if (k == VK_LEFT && g.opts[g.opt_sel].kind != O_REPLACE)
            g.size_gb = g.size_gb - step < g.min_gb ? g.min_gb : g.size_gb - step;
        else if (k == VK_UP)
            pick_option(g.opt_sel - 1);
        else if (k == VK_DOWN)
            pick_option(g.opt_sel + 1);
        else if (k == VK_TAB && g.ndisks > 1)
            choose_disk((g.disk_sel + 1) % g.ndisks), g.sel_y = 0;
        SetEvent(g.wake);
    } else if (g.page == P_MANAGE) {
        if (k == VK_UP && g.action > M_UPDATE)
            g.action--;
        else if (k == VK_DOWN && g.action < M_REMOVE)
            g.action++;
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
        g.shim = has_shim;
        g.image_bytes = image_size;
        g.min_gb = image_size ? (int)((image_size + 8192ull * 512 + (1ull << 30) - 1) >> 30) + 1 : 8;
        start_script(RUN_PROBE, L"probe.ps1", L"");
        return 0;
    case WM_APP_EXTRACTED:
        g.extracted = TRUE;
        if (!w && !g.error[0])
            _snwprintf(g.error, 1024, L"%s (system.img)", T[S_ERR_GENERIC]);
        if (g.pending_install) {
            g.pending_install = FALSE;
            if (w) {
                run_install();
            } else {
                g.busy = FALSE;
                go(P_ERROR, 1);
            }
        }
        SetEvent(g.wake);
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
        if (g.page == P_PLACE) {
            POINT pt = {(short)LOWORD(l), (short)HIWORD(l)};
            ScreenToClient(h, &pt);
            int id = hit_at(pt.x, pt.y), up = GET_WHEEL_DELTA_WPARAM(w) > 0;
            if (id >= ID_OPT0 && id < ID_OPT0 + MAX_OPTS && g.nopts > MAX_ROWS) {
                g.opt_scroll += up ? -1 : 1;
                g.opt_scroll = g.opt_scroll < 0                    ? 0
                               : g.opt_scroll > g.nopts - MAX_ROWS ? g.nopts - MAX_ROWS
                                                                   : g.opt_scroll;
                g.sel_y = 0;
                SetEvent(g.wake);
            } else {
                key(up ? VK_RIGHT : VK_LEFT);
            }
        }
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
    demo_fresh = demo && wcsstr(cmd, L"--fresh");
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
    /* what comes over from Windows unless the user says otherwise */
    for (int i = 0; i < 6; i++)
        g.take[i] = i != T_FILES;
    for (int i = 0; i < NFOLDERS; i++)
        g.folder[i] = i != 5; /* videos are big */
    g.menu_s = 3;
    g.action = M_UPDATE;
    g.min_gb = 8;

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
    /* centred on the monitor the cursor is on, at that monitor's scale */
    POINT cur;
    GetCursorPos(&cur);
    MONITORINFO mi = {0};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY), &mi);
    SetWindowPos(g.hwnd, NULL, mi.rcWork.left, mi.rcWork.top, 100, 100, SWP_NOZORDER | SWP_NOACTIVATE);
    resize_surface();
    int x = (mi.rcWork.left + mi.rcWork.right - g.fw) / 2, y = (mi.rcWork.top + mi.rcWork.bottom - g.fh) / 2;
    SetWindowPos(g.hwnd, NULL, x, y, g.fw, g.fh, SWP_NOZORDER);
    if (GetDpiForWindow(g.hwnd) / 96.0f != g.s) {
        resize_surface();
        SetWindowPos(g.hwnd, NULL, x, y, g.fw, g.fh, SWP_NOZORDER);
    }

    g.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    CloseHandle(CreateThread(NULL, 0, unpack, NULL, 0, NULL));
    g.open_t0 = g.page_t0 = now_s() + 0.05;
    g.page = g.prev_page = P_WELCOME;
    render();
    ShowWindow(g.hwnd, SW_SHOW);
    CloseHandle(CreateThread(NULL, 0, pacer, NULL, 0, NULL));
    SetEvent(g.wake);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
