#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/shell.h>
#include <synth/string.h>

#include "internal.h"

/* How windows, their buttons and the controls inside them are drawn. Everything here is a setting (config <name>),
   so a pack (pack.c) can carry it and Settings > Appearance can show it; wm.c and ui.c only read `wstyle`. */

struct wstyle wstyle = {
    .material = WM_OPAQUE,
    .opacity = 88,
    .edge = WE_HALO,
    .edge_width = 1,
    .edge_span = 0, /* 0: fades toward the corners, 1: the whole width */
    .edge_shape = 0, /* 0: along the top, 1: around the window */
    .radius = -1,
    .shadow = 0,
    .border = 0, /* 0: the system's, 1: none, 2: the accent */
    .title_align = 0,
    .lights = WL_CAPSULE,
    .controls = WC_GLASS,
    .shape = WS_PILL,
};

static int glass_tint = 50, glass_vibrancy = 50;

int gui_glass_tint(void)
{
    return glass_tint;
}

int gui_glass_vibrancy(void)
{
    return glass_vibrancy;
}

static int enum_set(const char *value, const char *const *names, int n, int *out)
{
    for (int i = 0; i < n; i++)
        if (!str_casecmp(value, names[i])) {
            if (*out != i) {
                *out = i;
                gui_restyle();
            }
            return 0;
        }
    return E_INVAL;
}

static int range_set(const char *value, int min, int max, int *out)
{
    long v;
    if (!str_parse_long(value, &v) || v < min || v > max)
        return E_INVAL;
    if (*out != (int)v) {
        *out = (int)v;
        gui_restyle();
    }
    return 0;
}

#define STYLE_ENUM(ID, NAME, VALUES, SUMMARY, VAR, ...)                                                       \
    static const char *const ID##_names[] = {__VA_ARGS__};                                                    \
    static void ID##_get(char *buf, size_t cap)                                                               \
    {                                                                                                         \
        str_copy(buf, ID##_names[VAR], cap);                                                                  \
    }                                                                                                         \
    static int ID##_set(struct shell *sh, const char *value)                                                  \
    {                                                                                                         \
        UNUSED(sh);                                                                                           \
        return enum_set(value, ID##_names, (int)ARRAY_SIZE(ID##_names), &VAR);                                \
    }                                                                                                         \
    static const struct setting ID##_setting = {NAME, VALUES, SUMMARY, ID##_get, ID##_set};                   \
    SETTING(ID##_setting)

#define STYLE_RANGE(ID, NAME, VALUES, SUMMARY, VAR, MIN_, MAX_)                                               \
    static void ID##_get(char *buf, size_t cap)                                                               \
    {                                                                                                         \
        ksnprintf(buf, cap, "%d", VAR);                                                                       \
    }                                                                                                         \
    static int ID##_set(struct shell *sh, const char *value)                                                  \
    {                                                                                                         \
        UNUSED(sh);                                                                                           \
        return range_set(value, MIN_, MAX_, &VAR);                                                            \
    }                                                                                                         \
    static const struct setting ID##_setting = {NAME, VALUES, SUMMARY, ID##_get, ID##_set};                   \
    SETTING(ID##_setting)

STYLE_ENUM(material, "windowmaterial", "opaque|glass",
           "what windows are made of: opaque, or glass that shows a frosted picture of what lies behind", wstyle.material,
           "opaque", "glass");
STYLE_RANGE(opacity, "windowopacity", "40..100", "how solid a glass window is, percent (88 normal)", wstyle.opacity, 40, 100);
STYLE_ENUM(edge, "windowedge", "halo|accent|light|none",
           "the line of light along the focused window: the colors of SynthOS, the accent, white, or nothing",
           wstyle.edge, "halo", "accent", "light", "none");
STYLE_RANGE(edge_width, "windowedgewidth", "1..3", "how thick that line is, in pixels", wstyle.edge_width, 1, 3);
STYLE_ENUM(edge_span, "windowedgespan", "fade|full", "the line fades toward the corners, or runs the whole width",
           wstyle.edge_span, "fade", "full");
STYLE_ENUM(edge_shape, "windowedgeshape", "top|outline", "the line runs along the top of the window or all around it",
           wstyle.edge_shape, "top", "outline");
STYLE_ENUM(shadow, "windowshadow", "none|soft|strong", "the shadow under windows", wstyle.shadow, "none", "soft",
           "strong");
STYLE_ENUM(border, "windowborder", "default|none|accent", "the thin line around windows", wstyle.border, "default",
           "none", "accent");
STYLE_ENUM(title_align, "titlealign", "left|center", "where the title of a window sits", wstyle.title_align, "left",
           "center");
STYLE_ENUM(lights, "lightstyle", "capsule|dots|symbols", "the close, minimize and zoom buttons of windows",
           wstyle.lights, "capsule", "dots", "symbols");
STYLE_ENUM(controls, "controlstyle", "glass|soft|flat|outline",
           "buttons, switches, sliders and fields: liquid glass, soft translucent, flat, or outlined",
           wstyle.controls, "glass", "soft", "flat", "outline");
STYLE_ENUM(shape, "controlshape", "pill|rounded|square", "how round buttons and other controls are", wstyle.shape,
           "pill", "rounded", "square");
STYLE_RANGE(glass_tint_, "glasstint", "0..100", "how strongly the glass is tinted, percent (50 normal)", glass_tint, 0,
            100);
STYLE_RANGE(glass_vibrancy_, "glassvibrancy", "0..100", "how vivid the colors behind the glass are (50 normal)",
            glass_vibrancy, 0, 100);

/* windowradius: auto, or 0..32 pixels */
static void get_radius(char *buf, size_t cap)
{
    if (wstyle.radius < 0)
        str_copy(buf, "auto", cap);
    else
        ksnprintf(buf, cap, "%d", wstyle.radius);
}

static int set_radius(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (!strcmp(value, "auto")) {
        if (wstyle.radius != -1) {
            wstyle.radius = -1;
            gui_restyle();
        }
        return 0;
    }
    return range_set(value, 0, 32, &wstyle.radius);
}

static const struct setting s_radius = {"windowradius", "auto|0..32", "how round the corners of windows are", get_radius,
                                        set_radius};
SETTING(s_radius);

/* windowhalo, the old on/off form of windowedge */
static void get_halo(char *buf, size_t cap)
{
    str_copy(buf, wstyle.edge == WE_NONE ? "off" : "on", cap);
}

static int set_halo(struct shell *sh, const char *value)
{
    UNUSED(sh);
    bool on;
    int e = setting_flag(value, &on);
    if (e)
        return e;
    int want = on ? (wstyle.edge == WE_NONE ? WE_HALO : wstyle.edge) : WE_NONE;
    if (want != wstyle.edge) {
        wstyle.edge = want;
        gui_restyle();
    }
    return 0;
}

static const struct setting s_halo = {"windowhalo", "on|off", "a line of light along the focused window (see windowedge)",
                                      get_halo, set_halo};
SETTING(s_halo);
