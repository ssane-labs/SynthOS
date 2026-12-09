#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/module.h>
#include <synth/net.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "systool.h"

/* Local Share: files between computers on the same network. A computer that lets others send it files answers
   a broadcast on UDP 47821 with its name; a file goes over TCP 47822 as one header line "SYNTHSHARE1 <size>
   <sender>\n<file name>\n" and then its bytes, and lands in Downloads. Nothing is encrypted: it is for the
   home network. */

#define DISCOVER_PORT 47821
#define FILE_PORT 47822
#define MAX_PEERS 16
#define CHUNK 16384

struct peer {
    uint32_t ip;
    char name[48];
};

static struct peer peers[MAX_PEERS];
static int npeers;
static int udp = -1, listener = -1;

static struct { /* a file coming in */
    int sock;
    struct file *f;
    uint32_t left;
    char head[320];
    size_t hlen;
    char path[PATH_MAX_LEN], from[48];
    uint64_t last;
} in = {.sock = -1};

static struct { /* a file going out */
    int sock;
    struct file *f;
    bool connected;
    uint32_t left;
    char path[PATH_MAX_LEN], to[48], status[160];
    uint64_t started;
} out = {.sock = -1};

static char *buf;

static void my_name(char *name, size_t cap)
{
    const struct setting *st = setting_find("hostname");
    name[0] = 0;
    if (st && st->get)
        st->get(name, cap);
    if (!name[0])
        str_copy(name, "SynthOS", cap);
}

static bool receiving(void)
{
    return app_state_on("share", "receive", false);
}

/* the UDP socket that answers who is there, and the listener, while receiving is on */
static void sockets(void)
{
    if (udp < 0 && net_enabled()) {
        udp = net_socket(NET_UDP);
        if (udp >= 0 &&
            net_bind(udp, 0, DISCOVER_PORT) != 0) { /* someone else has the port: ask from any port */
            net_close(udp);
            udp = net_socket(NET_UDP);
            if (udp >= 0)
                net_bind(udp, 0, 0);
        }
    }
    if (receiving() && listener < 0 && net_enabled()) {
        listener = net_socket(NET_TCP);
        if (listener >= 0 && (net_bind(listener, 0, FILE_PORT) != 0 || net_listen(listener, 2) != 0)) {
            net_close(listener);
            listener = -1;
        }
    } else if (!receiving() && listener >= 0) {
        net_close(listener);
        listener = -1;
    }
}

static void add_peer(uint32_t ip, const char *name)
{
    for (int i = 0; i < npeers; i++)
        if (peers[i].ip == ip) {
            str_copy(peers[i].name, name, sizeof(peers[i].name));
            return;
        }
    if (npeers < MAX_PEERS) {
        peers[npeers].ip = ip;
        str_copy(peers[npeers++].name, name, sizeof(peers[0].name));
    }
}

static void discover(void)
{
    sockets();
    npeers = 0;
    if (udp >= 0)
        net_sendto(udp, "SYNTHSHARE?", 11, 0xffffffffu, DISCOVER_PORT);
}

static void udp_step(void)
{
    char msg[80];
    uint32_t ip;
    uint16_t port;
    long n;
    while (udp >= 0 && (n = net_recvfrom(udp, msg, sizeof(msg) - 1, &ip, &port)) > 0) {
        msg[n] = 0;
        uint32_t mine;
        if (net_interface_addr(0, &mine, NULL) && ip == mine)
            continue;
        if (!strcmp(msg, "SYNTHSHARE?") && receiving()) {
            char reply[64] = "SYNTHSHARE!";
            my_name(reply + 11, sizeof(reply) - 11);
            net_sendto(udp, reply, strlen(reply), ip, port);
        } else if (!strncmp(msg, "SYNTHSHARE!", 11)) {
            add_peer(ip, msg + 11);
        }
    }
}

static void in_end(const char *why)
{
    if (in.f)
        vfs_close(in.f);
    if (in.sock >= 0)
        net_close(in.sock);
    if (why && in.path[0]) {
        if (in.left) /* a part of a file is no use */
            vfs_unlink(in.path);
        char text[200];
        ksnprintf(text, sizeof(text),
                  in.left ? "%s from %s did not arrive: %s" : "%s from %s is in Downloads",
                  path_basename(in.path), in.from, why);
        if (gui_active())
            gui_notify("Local Share", text);
    }
    in = (typeof(in)){.sock = -1};
}

/* the header has come: a safe name in Downloads, not over another file */
static int in_open(void)
{
    char *nl = strchr(in.head, '\n'), *name = nl ? nl + 1 : NULL, *end = name ? strchr(name, '\n') : NULL;
    if (!end || strncmp(in.head, "SYNTHSHARE1 ", 12))
        return E_INVAL;
    *nl = *end = 0;
    char *sender = strchr(in.head + 12, ' ');
    in.left = (uint32_t)str_to_long(in.head + 12, NULL, 10);
    str_copy(in.from, sender ? sender + 1 : "someone", sizeof(in.from));
    const char *base = path_basename(name);
    char clean[NAME_MAX_LEN];
    size_t k = 0;
    for (const char *c = base; *c && k + 1 < sizeof(clean); c++)
        clean[k++] = (*c == '/' || *c == '\\' || (unsigned char)*c < 32) ? '_' : *c;
    clean[k] = 0;
    if (!k || !strcmp(clean, ".") || !strcmp(clean, ".."))
        str_copy(clean, "file", sizeof(clean));
    char dir[PATH_MAX_LEN];
    ksnprintf(dir, sizeof(dir), "%s/Downloads", user_home());
    vfs_mkdirs(dir);
    ksnprintf(in.path, sizeof(in.path), "%s/%s", dir, clean);
    for (int i = 1; vfs_exists(in.path) && i < 100; i++) {
        char *dot = strrchr(clean, '.');
        int stem = dot && dot != clean ? (int)(dot - clean) : (int)strlen(clean);
        ksnprintf(in.path, sizeof(in.path), "%s/%.*s (%d)%s", dir, stem, clean, i, clean + stem);
    }
    return vfs_open(in.path, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &in.f);
}

static void in_step(void)
{
    if (in.sock < 0 && listener >= 0) {
        uint32_t ip;
        uint16_t port;
        int s = net_accept(listener, &ip, &port);
        if (s >= 0) {
            in.sock = s;
            in.last = hal_ticks_ms();
        }
    }
    if (in.sock < 0)
        return;
    for (int rounds = 0; rounds < 64; rounds++) {
        long n;
        if (!in.f) {
            n = net_recv(in.sock, in.head + in.hlen, 1);
            if (n == 1) {
                in.hlen++;
                in.head[in.hlen] = 0;
                char *nl = strchr(in.head, '\n');
                if (nl && strchr(nl + 1, '\n')) {
                    if (in_open() != 0) {
                        in_end(NULL);
                        return;
                    }
                    if (!in.left) {
                        in_end("done");
                        return;
                    }
                } else if (in.hlen + 2 >= sizeof(in.head)) {
                    in_end(NULL);
                    return;
                }
                continue;
            }
        } else {
            n = net_recv(in.sock, buf, MIN((size_t)CHUNK, (size_t)in.left));
            if (n > 0) {
                if (vfs_write(in.f, buf, (size_t)n) != n) {
                    in_end("the disk is full");
                    return;
                }
                in.left -= (uint32_t)n;
                in.last = hal_ticks_ms();
                if (!in.left) {
                    net_send(in.sock, "OK\n", 3);
                    in_end("done");
                    return;
                }
                continue;
            }
        }
        if (n == 0 || (n < 0 && n != E_AGAIN))
            in_end("the connection was closed");
        else if (hal_ticks_ms() - in.last > 30000)
            in_end("it stopped coming");
        return;
    }
}

static void out_end(const char *status)
{
    if (out.f)
        vfs_close(out.f);
    if (out.sock >= 0)
        net_close(out.sock);
    out.f = NULL;
    out.sock = -1;
    str_copy(out.status, status, sizeof(out.status));
    if (gui_active())
        gui_notify("Local Share", status);
}

static int send_start(const char *path, uint32_t ip, const char *to)
{
    if (out.sock >= 0)
        return E_BUSY;
    struct vstat st;
    if (vfs_stat(path, &st) != 0 || st.type == VN_DIR)
        return E_NOENT;
    if (!buf && !(buf = kmalloc(CHUNK)))
        return E_NOMEM;
    out.sock = net_socket(NET_TCP);
    if (out.sock < 0)
        return E_IO;
    int err = net_connect_start(out.sock, ip, FILE_PORT);
    if (err && err != E_AGAIN) {
        net_close(out.sock);
        out.sock = -1;
        return err;
    }
    str_copy(out.path, path, sizeof(out.path));
    str_copy(out.to, to, sizeof(out.to));
    out.left = st.size;
    out.connected = false;
    out.f = NULL;
    out.started = hal_ticks_ms();
    ksnprintf(out.status, sizeof(out.status), "Sending %s to %s…", path_basename(path), to);
    return 0;
}

static void out_step(void)
{
    if (out.sock < 0)
        return;
    if (!out.connected) {
        if (net_error(out.sock)) {
            out_end("The other computer did not answer");
            return;
        }
        if (!net_connected(out.sock)) {
            if (hal_ticks_ms() - out.started > 10000)
                out_end("The other computer did not answer");
            return;
        }
        char head[320], me[48];
        my_name(me, sizeof(me));
        int n =
            ksnprintf(head, sizeof(head), "SYNTHSHARE1 %u %s\n%s\n", out.left, me, path_basename(out.path));
        if (net_send(out.sock, head, (size_t)n) != n || vfs_open(out.path, VFS_READ, &out.f) != 0) {
            out_end("The file could not be sent");
            return;
        }
        out.connected = true;
    }
    for (int rounds = 0; rounds < 32 && out.left; rounds++) {
        if (!net_writable(out.sock))
            return;
        long n = vfs_read(out.f, buf, MIN((size_t)CHUNK, (size_t)out.left));
        if (n <= 0) {
            out_end("The file could not be read");
            return;
        }
        long sent = net_send(out.sock, buf, (size_t)n);
        if (sent == E_AGAIN) {
            vfs_seek(out.f, -(long)n, VFS_SEEK_CUR);
            return;
        }
        if (sent < 0) {
            out_end("The connection was closed");
            return;
        }
        if (sent < n)
            vfs_seek(out.f, -(long)(n - sent), VFS_SEEK_CUR);
        out.left -= (uint32_t)sent;
    }
    if (!out.left) {
        char done[160];
        ksnprintf(done, sizeof(done), "%s was sent to %s", path_basename(out.path), out.to);
        net_shutdown(out.sock);
        out_end(done);
    }
}

static void step(void)
{
    if (!buf && !(buf = kmalloc(CHUNK)))
        return;
    sockets();
    udp_step();
    in_step();
    out_step();
}

/* ---- the window ---- */

struct share_win {
    struct ui_state st;
    int selected;
};

static struct window *open_win;

static void picked(void *ctx, const char *path)
{
    UNUSED(ctx);
    if (!path || !open_win || !wm_window_alive(open_win))
        return;
    struct share_win *s = open_win->data;
    if (s->selected < 0 || s->selected >= npeers)
        return;
    int err = send_start(path, peers[s->selected].ip, peers[s->selected].name);
    if (err)
        ksnprintf(out.status, sizeof(out.status), "Cannot send it: %s", err_str(err));
}

static void frame(struct ui *ui, void *data)
{
    struct share_win *s = data;
    int W = ui->win->surface.w, H = ui->win->surface.h, x = 24, w = W - 48, y = TOOLBAR_HEIGHT + 8;
    if (ui->c)
        gfx_clear(ui->c, (struct rect){0, 0, W, H}, style.content);
    ui_label(ui, (struct rect){0, 0, W, TOOLBAR_HEIGHT}, "Local Share", &font_bold, style.text, ALIGN_CENTER);
    bool on = receiving();
    ui_label(ui, (struct rect){x, y, w - 60, 24}, "Let computers on this network send me files", &font_sans,
             style.text, ALIGN_LEFT);
    if (ui_switch(ui, (struct rect){x + w - 44, y + 2, 44, 22}, &on)) {
        app_state_set_on("share", "receive", on);
        sockets();
    }
    y += 26;
    char name[48], line[120];
    my_name(name, sizeof(name));
    ksnprintf(line, sizeof(line),
              on ? "Others see this computer as \"%s\"; files land in Downloads."
                 : "Turned off: this computer is not seen by others.",
              name);
    ui_label(ui, (struct rect){x, y, w, 18}, line, &font_small, style.secondary, ALIGN_LEFT);
    y += 34;
    ui_label(ui, (struct rect){x, y, w - 130, 22}, "Computers nearby", &font_bold, style.text, ALIGN_LEFT);
    if (ui_button(ui, (struct rect){x + w - 110, y - 4, 110, 28}, "Look Again"))
        discover();
    y += 28;
    int list_h = H - y - 90;
    if (ui->c)
        gfx_round(ui->c, (struct rect){x, y, w, list_h}, 10, style.group);
    if (!npeers)
        ui_label(ui, (struct rect){x, y, w, list_h}, "No one yet: the other computer turns on Local Share",
                 &font_small, style.tertiary, ALIGN_CENTER);
    for (int i = 0; i < npeers && (i + 1) * 32 < list_h; i++) {
        struct rect r = {x + 6, y + 6 + i * 32, w - 12, 30};
        bool sel = s->selected == i;
        if (ui->c && sel)
            gfx_round(ui->c, r, 6, style.selection);
        char ip[20];
        net_format_ip(peers[i].ip, ip, sizeof(ip));
        if (ui->c)
            gfx_symbol(ui->c, r.x + 8, r.y + 6, SYM_DISPLAY, 18, sel ? ui_row_text(true) : style.accent);
        ui_label(ui, (struct rect){r.x + 36, r.y, r.w - 160, r.h}, peers[i].name, &font_sans,
                 ui_row_text(sel), ALIGN_LEFT);
        ui_label(ui, (struct rect){r.x + r.w - 130, r.y, 120, r.h}, ip, &font_small, ui_row_text(sel),
                 ALIGN_RIGHT);
        if (ui_hover(ui, r) && ui->e && ui->e->type == EV_MOUSE_DOWN)
            s->selected = i;
    }
    int by = H - 46;
    ui_label(ui, (struct rect){x, by - 30, w, 20}, out.status, &font_small, style.secondary, ALIGN_LEFT);
    bool can = s->selected >= 0 && s->selected < npeers && out.sock < 0;
    if (can && ui_button_primary(ui, (struct rect){x + w - 140, by, 140, 30}, "Send a File…")) {
        struct gui_picker o = {.title = "Send a File", .button = "Send"};
        gui_file_picker(ui->win, &o, picked, NULL);
    }
}

static void paint(struct window *w, struct canvas *c)
{
    struct share_win *s = w->data;
    ui_run(w, &s->st, c, NULL, frame, s);
}

static void event(struct window *w, struct gui_event *e)
{
    struct share_win *s = w->data;
    ui_run(w, &s->st, NULL, e, frame, s);
}

static void destroy(struct window *w)
{
    kfree(w->data);
    if (open_win == w)
        open_win = NULL;
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    if (open_win && wm_window_alive(open_win)) {
        wm_show(open_win);
        return;
    }
    struct share_win *s = kzalloc(sizeof(*s));
    if (!s)
        return;
    s->selected = -1;
    discover();
    open_win = wm_open("Local Share", ICON_FOLDER, 520, 420, &ops, s, WIN_FULLSIZE | WIN_NOTITLE);
    if (open_win)
        open_win->toolbar_h = TOOLBAR_HEIGHT;
    else
        kfree(s);
}

static void tick(void)
{
    int before = npeers;
    bool busy = in.sock >= 0 || out.sock >= 0;
    step();
    if (open_win && wm_window_alive(open_win) && (busy || npeers != before || in.sock >= 0 || out.sock >= 0))
        wm_invalidate(open_win);
}

static const struct gui_app share_app = {.name = "Local Share",
                                         .description = "Send files to computers on the same network",
                                         .icon = ICON_FOLDER,
                                         .launch = launch};

COMMAND(share, NULL, "net", "share [list | receive on|off | send <file> <computer or address>]",
        "send files to computers on the same network, or let them send to this one")
{
    const char *op = argc > 1 ? argv[1] : "list";
    if (!strcmp(op, "receive") && argc == 3) {
        app_state_set_on("share", "receive", !strcmp(argv[2], "on"));
        sockets();
        sh_printf(sh, "receiving is %s\n", receiving() ? "on: files land in Downloads" : "off");
        return 0;
    }
    if (!strcmp(op, "list")) {
        discover();
        uint64_t until = hal_ticks_ms() + 1500;
        while (hal_ticks_ms() < until) {
            net_wait(50);
            step();
        }
        for (int i = 0; i < npeers; i++) {
            char ip[20];
            net_format_ip(peers[i].ip, ip, sizeof(ip));
            sh_printf(sh, "%-16s %s\n", ip, peers[i].name);
        }
        if (!npeers)
            sh_puts(sh, "no computers with Local Share turned on were found\n");
        return 0;
    }
    if (!strcmp(op, "send") && argc == 4) {
        uint32_t ip = 0;
        const char *to = argv[3];
        if (!net_parse_ip(to, &ip)) {
            discover();
            uint64_t until = hal_ticks_ms() + 1500;
            while (hal_ticks_ms() < until && !ip) {
                net_wait(50);
                step();
                for (int i = 0; i < npeers && !ip; i++)
                    if (!str_casecmp(peers[i].name, to))
                        ip = peers[i].ip;
            }
            if (!ip)
                return sh_error(sh, "share", "no computer named %s; see 'share list'", to);
        }
        char path[PATH_MAX_LEN];
        if (path_resolve(sh->cwd, argv[2], path, sizeof(path)) != 0)
            return sh_error(sh, "share", "bad path %s", argv[2]);
        int err = send_start(path, ip, to);
        if (err)
            return sh_error(sh, "share", "%s", err_str(err));
        while (out.sock >= 0) {
            net_wait(10);
            step();
        }
        sh_printf(sh, "%s\n", out.status);
        return 0;
    }
    return command_usage(sh, command_find("share"));
}

static const struct command *const commands[] = {&cmddef_share};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL,
                                      NULL};
GUI_APP_FULL(&share_app, tick, &ext);
