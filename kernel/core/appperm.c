#include <synth/appperm.h>
#include <synth/command.h>
#include <synth/config.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vfs.h>
#if CONFIG_GUI
#include <synth/gui.h>
#endif

#ifdef __x86_64__

/* /home/.app-permissions keeps one line per program and permission: "<program>\t<what>\tallow|block" */

#define PERM_FILE "/home/.app-permissions"
#define MAX_PERMS 128

static struct appperm perms[MAX_PERMS];
static int count = -1;

static void load(void)
{
    if (count >= 0)
        return;
    count = 0;
    char *data;
    size_t size;
    if (vfs_read_all(PERM_FILE, &data, &size) != 0)
        return;
    for (char *line = data; line && *line && count < MAX_PERMS;) {
        char *nl = strchr(line, '\n'), *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (nl)
            *nl = 0;
        if (t2) {
            *t1 = *t2 = 0;
            str_copy(perms[count].program, line, APPPERM_NAME);
            str_copy(perms[count].what, t1 + 1, sizeof(perms[0].what));
            perms[count++].allow = strcmp(t2 + 1, "block") != 0;
        }
        line = nl ? nl + 1 : NULL;
    }
    kfree(data);
}

static void save(void)
{
    char *out = kmalloc((size_t)count * (APPPERM_NAME + 32) + 1);
    if (!out)
        return;
    size_t len = 0;
    for (int i = 0; i < count; i++)
        len += (size_t)ksnprintf(out + len, APPPERM_NAME + 32, "%s\t%s\t%s\n", perms[i].program,
                                 perms[i].what, perms[i].allow ? "allow" : "block");
    vfs_write_all(PERM_FILE, out, len);
    kfree(out);
}

static struct appperm *find(const char *program, const char *what)
{
    load();
    for (int i = 0; i < count; i++)
        if (!str_casecmp(perms[i].program, program) && !strcmp(perms[i].what, what))
            return &perms[i];
    return NULL;
}

int appperm_set(const char *program, const char *what, bool allow)
{
    struct appperm *p = find(program, what);
    if (!p) {
        if (count >= MAX_PERMS)
            return E_NOSPC;
        p = &perms[count++];
        str_copy(p->program, program, APPPERM_NAME);
        str_copy(p->what, what, sizeof(p->what));
    }
    p->allow = allow;
    save();
    return 0;
}

bool appperm_allowed(const char *program, const char *what)
{
    if (!program || !*program)
        return true;
    struct appperm *p = find(program, what);
    if (p)
        return p->allow;
    appperm_set(program, what, true); /* the first time: listed, allowed, and said */
#if CONFIG_GUI
    if (gui_active()) {
        char text[160];
        ksnprintf(text, sizeof(text), "%s uses the network. Block it in Settings, Privacy & Security.",
                  program);
        gui_notify("Network access", text);
    }
#endif
    return true;
}

int appperm_list(struct appperm *out, int max)
{
    load();
    int n = MIN(count, max);
    memcpy(out, perms, sizeof(*out) * (size_t)n);
    return n;
}

COMMAND(appperm, NULL, "net", "appperm [list | <program> network allow|block]",
        "what each Windows program may do: block or allow its network access")
{
    if (argc <= 2) {
        load();
        for (int i = 0; i < count; i++)
            sh_printf(sh, "%-32s %-10s %s\n", perms[i].program, perms[i].what,
                      perms[i].allow ? "allow" : "block");
        if (!count)
            sh_puts(sh, "no program has asked for anything yet\n");
        return 0;
    }
    if (argc != 4 || strcmp(argv[2], "network") || (strcmp(argv[3], "allow") && strcmp(argv[3], "block")))
        return command_usage(sh, command_find("appperm"));
    int err = appperm_set(argv[1], argv[2], !strcmp(argv[3], "allow"));
    return err ? sh_error(sh, "appperm", "%s", err_str(err)) : 0;
}

#endif
