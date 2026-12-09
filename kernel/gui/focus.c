#include <synth/command.h>
#include <synth/config.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>

#include "internal.h"

/* Focus: for a number of minutes notifications stay quiet, the Dock hides, the menu bar counts down and the apps
   named to block do not open. When the time is up everything is as before and a notification says so. */

static uint32_t focus_end, focus_length;
static char saved_dnd[8], saved_dock[16], blocked[160];

static void current(const char *name, char *buf, size_t cap)
{
    const struct setting *st = setting_find(name);
    buf[0] = 0;
    if (st)
        st->get(buf, cap);
}

int focus_minutes_left(void)
{
    uint32_t now = time_now();
    return focus_end && now < focus_end ? (int)((focus_end - now + 59) / 60) : 0;
}

static void focus_stop(bool done)
{
    if (!focus_end)
        return;
    focus_end = 0;
    blocked[0] = 0;
    setting_apply(shell_current(), "dnd", saved_dnd[0] ? saved_dnd : "off");
    setting_apply(shell_current(), "dockmode", saved_dock[0] ? saved_dock : "show");
    chrome_changed();
    if (done) {
        char text[96];
        ksnprintf(text, sizeof(text), "%u minutes of focus. Time for a break.", (unsigned)(focus_length / 60));
        gui_notify("Focus session done", text);
    }
}

void focus_start(int minutes, const char *block)
{
    if (!focus_end) {
        current("dnd", saved_dnd, sizeof(saved_dnd));
        current("dockmode", saved_dock, sizeof(saved_dock));
    }
    focus_length = (uint32_t)minutes * 60;
    focus_end = time_now() + focus_length;
    str_copy(blocked, block ? block : "", sizeof(blocked));
    setting_apply(shell_current(), "dnd", "on");
    if (strcmp(saved_dock, "off"))
        setting_apply(shell_current(), "dockmode", "autohide");
    chrome_changed();
}

#ifdef __x86_64__ /* the 32-bit kernel has no room for it */
/* Quiet hours: Do Not Disturb turns itself on at the start of the window every day and off at its end (only
   when it was the schedule that turned it on) */
static int quiet_from = -1, quiet_to = -1; /* minutes of the day */
static bool quiet_on;

static void quiet_tick(void)
{
    if (quiet_from < 0)
        return;
    struct rtc_time t;
    time_local(&t);
    int now = t.hour * 60 + t.minute;
    bool inside =
        quiet_from <= quiet_to ? now >= quiet_from && now < quiet_to : now >= quiet_from || now < quiet_to;
    if (inside == quiet_on)
        return;
    quiet_on = inside;
    if (inside || gui_setting_on("dnd"))
        setting_apply(shell_current(), "dnd", inside ? "on" : "off");
    chrome_changed();
}

static void get_quiet(char *buf, size_t cap)
{
    if (quiet_from < 0)
        str_copy(buf, "off", cap);
    else
        ksnprintf(buf, cap, "%02d:%02d-%02d:%02d", quiet_from / 60, quiet_from % 60, quiet_to / 60,
                  quiet_to % 60);
}

static int set_quiet(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (!strcmp(value, "off")) {
        if (quiet_on && gui_setting_on("dnd"))
            setting_apply(shell_current(), "dnd", "off");
        quiet_from = quiet_to = -1;
        quiet_on = false;
        chrome_changed();
        return 0;
    }
    long h1, m1, h2, m2;
    const char *end;
    h1 = str_to_long(value, &end, 10);
    if (*end != ':')
        return E_INVAL;
    m1 = str_to_long(end + 1, &end, 10);
    if (*end != '-')
        return E_INVAL;
    h2 = str_to_long(end + 1, &end, 10);
    if (*end != ':')
        return E_INVAL;
    m2 = str_to_long(end + 1, &end, 10);
    if (*end || h1 > 23 || h2 > 23 || m1 > 59 || m2 > 59 || h1 < 0 || h2 < 0 || m1 < 0 || m2 < 0)
        return E_INVAL;
    quiet_from = (int)(h1 * 60 + m1);
    quiet_to = (int)(h2 * 60 + m2);
    quiet_on = false;
    quiet_tick();
    return 0;
}

static const struct setting s_quiet = {"quiethours", "off|HH:MM-HH:MM",
                                       "Do Not Disturb by itself every day between these times", get_quiet,
                                       set_quiet};
SETTING(s_quiet);
#endif

void focus_tick(void)
{
    if (focus_end && time_now() >= focus_end)
        focus_stop(true);
#ifdef __x86_64__
    static uint32_t checked;
    if (time_now() != checked) {
        checked = time_now();
        quiet_tick();
    }
#endif
}

/* true when the app has to wait for the end of the session */
bool focus_blocks(const char *app)
{
    if (!focus_minutes_left() || !blocked[0] || !app)
        return false;
    size_t n = strlen(app);
    for (const char *p = blocked; *p;) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !str_ncasecmp(p, app, n))
            return true;
        p += len + (e ? 1 : 0);
    }
    return false;
}

COMMAND(focus, NULL, "system", "focus [<minutes> [block <app>,<app>...] | stop]",
        "a focus session: quiet notifications, a hidden Dock, a countdown in the menu bar and blocked apps")
{
    if (argc == 1) {
        int left = focus_minutes_left();
        if (!left)
            sh_puts(sh, "no focus session; start one with focus 25\n");
        else
            sh_printf(sh, "Focus: %d min left%s%s\n", left, blocked[0] ? ", blocked: " : "", blocked);
        return 0;
    }
    if (!strcmp(argv[1], "stop")) {
        focus_stop(false);
        return 0;
    }
    long minutes = str_to_long(argv[1], NULL, 10);
    if (minutes < 1 || minutes > 600)
        return sh_error(sh, "focus", "say how many minutes, 1 to 600");
    char list[160] = "";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "block"))
            continue;
        if (list[0])
            str_append(list, ",", sizeof(list));
        str_append(list, argv[i], sizeof(list));
    }
    focus_start((int)minutes, list);
    sh_printf(sh, "Focus for %ld minutes%s%s\n", minutes, list[0] ? "; blocked: " : "", list);
    return 0;
}
