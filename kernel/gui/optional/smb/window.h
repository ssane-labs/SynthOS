/* "Network Drives": connect to a share, see the connected and saved ones, browse what a computer shares. */

struct drives_win {
    struct ui_state st;
    struct ui_text server, user, password;
    bool remember;
    struct ui_list list;
    struct saved *saved;
    int nsaved;
    struct share_entry *found; /* the shares of the computer in "server", after Show Shares */
    int nfound;
    char found_host[96];
    char note[160];
};

static struct window *drives_win;

struct drive_row {
    const struct share *live;
    const struct saved *saved;
};

static int drive_rows(struct drives_win *d, struct drive_row *rows, int max)
{
    int n = 0;
    for (int i = 0; i < MAX_SHARES && n < max; i++)
        if (shares[i])
            rows[n++] = (struct drive_row){shares[i], NULL};
    for (int i = 0; i < d->nsaved && n < max; i++)
        if (!find_share(d->saved[i].unc))
            rows[n++] = (struct drive_row){NULL, &d->saved[i]};
    return n;
}

static void drives_reload(struct drives_win *d)
{
    d->nsaved = d->saved ? load_saved(d->saved, MAX_SAVED) : 0;
}

static void draw_drive(struct canvas *c, struct rect row, int index, bool selected, void *ctx)
{
    struct drives_win *d = ctx;
    char top[240], sub[160];
    if (d->nfound) {
        const struct share_entry *e = &d->found[index];
        gfx_icon(c, row.x + 10, row.y + (row.h - 28) / 2, (e->type & 0xffff) == 1 ? ICON_FILE : ICON_FOLDER, 28);
        ksnprintf(top, sizeof(top), "%s", e->name);
        ksnprintf(sub, sizeof(sub), "%s", e->remark[0] ? e->remark : (e->type & 0xffff) == 1 ? "Printer" : "Folder");
    } else {
        struct drive_row rows[MAX_SHARES + MAX_SAVED];
        drive_rows(d, rows, ARRAY_SIZE(rows));
        const struct drive_row *r = &rows[index];
        gfx_icon(c, row.x + 10, row.y + (row.h - 28) / 2, ICON_NETDRIVE, 28);
        if (r->live) {
            ksnprintf(top, sizeof(top), "%s on %s", r->live->name, r->live->host);
            ksnprintf(sub, sizeof(sub), "%s  -  connected%s%s", r->live->mount, r->live->user[0] ? " as " : "",
                      r->live->user[0] ? r->live->user : r->live->c.guest ? " as guest" : "");
        } else {
            ksnprintf(top, sizeof(top), "%s", r->saved->unc + 2);
            ksnprintf(sub, sizeof(sub), "not connected  -  comes back at login");
        }
    }
    gfx_text_box(c, (struct rect){row.x + 48, row.y + 4, row.w - 56, row.h / 2}, &font_sans, top,
                 ui_row_text(selected), ALIGN_LEFT);
    gfx_text_box(c, (struct rect){row.x + 48, row.y + row.h / 2, row.w - 56, row.h / 2 - 4}, &font_small, sub,
                 selected ? ui_row_text(true) : style.secondary, ALIGN_LEFT);
}

static void drives_connect(struct drives_win *d, const char *unc)
{
    char host[96], name[80], user[96], why[120];
    str_copy(user, d->user.buf, sizeof(user));
    if (!parse_unc(unc, host, sizeof(host), name, sizeof(name), user, sizeof(user))) {
        /* a bare name: the computer */
        str_copy(host, unc, sizeof(host));
        name[0] = 0;
    }
    if (!host[0]) {
        str_copy(d->note, "Type the address of a server: //server/share", sizeof(d->note));
        return;
    }
    char domain[64] = "", *bs = strchr(user, '\\');
    if (bs) {
        *bs = 0;
        str_copy(domain, user, sizeof(domain));
        memmove(user, bs + 1, strlen(bs + 1) + 1);
    }
    if (!name[0]) { /* only a computer: show what it shares */
        if (!d->found)
            d->found = kmalloc(sizeof(*d->found) * 64);
        int n = d->found ? list_shares(host, user, d->password.buf, domain, d->found, 64, why, sizeof(why)) : 0;
        if (n < 0) {
            str_copy(d->note, why, sizeof(d->note));
            return;
        }
        int k = 0;
        for (int i = 0; i < n; i++)
            if ((d->found[i].type & 0xffff) == 0 && !(d->found[i].type & 0x80000000u) &&
                d->found[i].name[strlen(d->found[i].name) - 1] != '$')
                d->found[k++] = d->found[i];
        d->nfound = k;
        str_copy(d->found_host, host, sizeof(d->found_host));
        d->list.selected = 0;
        d->list.scroll = 0;
        ksnprintf(d->note, sizeof(d->note), k ? "%s shares %d folder%s: double-click one to connect"
                                              : "%s shares no folders with this user",
                  host, k, k == 1 ? "" : "s");
        return;
    }
    int err = attach(host, name, user, d->password.buf, domain, NULL, why, sizeof(why));
    if (err) {
        str_copy(d->note, why, sizeof(d->note));
        return;
    }
    char full[200];
    ksnprintf(full, sizeof(full), "//%s/%s", host, name);
    struct share *s = find_share(full);
    if (s && d->remember)
        save_share(s);
    drives_reload(d);
    d->nfound = 0;
    ksnprintf(d->note, sizeof(d->note), "%s is at %s", full, s ? s->mount : "/mnt");
    ui_text_set(&d->password, "");
    if (s)
        gui_open_file(s->mount);
}

static void drives_frame(struct ui *ui, void *data)
{
    struct drives_win *d = data;
    int W = ui->win->surface.w, H = ui->win->surface.h, x = 24, w = W - 48;
    ui_panel(ui, (struct rect){0, 0, W, H}, style.content);
    ui_label(ui, (struct rect){x, 40, w, 26}, "Connect to Server", &font_bold, style.text, ALIGN_LEFT);
    int y = 72, half = (w - 12) / 2;
    ui_textbox_hint(ui, (struct rect){x, y, w, 30}, &d->server,
                    "//server/share, smb://server/share or just a server name");
    ui_textbox_hint(ui, (struct rect){x, y + 38, half, 30}, &d->user, "User (empty: guest)");
    d->password.password = true;
    ui_textbox_hint(ui, (struct rect){x + half + 12, y + 38, half, 30}, &d->password, "Password");
    bool enter = ui->st->focus && ui_key(ui) == KEY_ENTER;
    ui_checkbox(ui, (struct rect){x, y + 80, 260, 24}, "Reconnect at login", &d->remember);
    bool go = ui_button_primary(ui, (struct rect){x + w - 110, y + 78, 110, 28}, "Connect");
    if ((go || enter) && d->server.len) {
        ui->consumed = true;
        drives_connect(d, d->server.buf);
        wm_invalidate(ui->win);
    }

    y += 124;
    ui_separator(ui, x, y, w);
    const char *head = d->nfound ? d->found_host : "Network Drives";
    ui_label(ui, (struct rect){x, y + 10, w - 140, 22}, head, &font_bold, style.text, ALIGN_LEFT);
    if (d->nfound && ui_button(ui, (struct rect){x + w - 90, y + 6, 90, 26}, "Back")) {
        d->nfound = 0;
        d->list.selected = 0;
    }
    struct drive_row rows[MAX_SHARES + MAX_SAVED];
    int n = d->nfound ? d->nfound : drive_rows(d, rows, ARRAY_SIZE(rows));
    d->list.count = n;
    d->list.row_h = 48;
    if (d->list.selected >= n)
        d->list.selected = n - 1;
    struct rect lr = {x, y + 40, w, H - (y + 40) - 70};
    int r = ui_list(ui, lr, &d->list, draw_drive, d);
    if (!n)
        ui_label(ui, (struct rect){x, lr.y + lr.h / 2 - 10, w, 20},
                 "No network drives. Type a server above, or just its name to see what it shares.", &font_sans,
                 style.tertiary, ALIGN_CENTER);
    int by = H - 54, sel = d->list.selected;
    if (d->nfound && sel >= 0 && sel < n) {
        if (r == LIST_ACTIVATE || ui_button_primary(ui, (struct rect){x + w - 110, by, 110, 30}, "Connect")) {
            char unc[200];
            ksnprintf(unc, sizeof(unc), "//%s/%s", d->found_host, d->found[sel].name);
            ui_text_set(&d->server, unc);
            drives_connect(d, unc);
        }
    } else if (!d->nfound && sel >= 0 && sel < n) {
        const struct drive_row *row = &rows[sel];
        if (row->live) {
            if (r == LIST_ACTIVATE || ui_button_primary(ui, (struct rect){x + w - 110, by, 110, 30}, "Open"))
                gui_open_file(row->live->mount);
            if (ui_button(ui, (struct rect){x + w - 230, by, 110, 30}, "Disconnect")) {
                int err = detach((struct share *)row->live);
                str_copy(d->note, err ? err_str(err) : "Disconnected", sizeof(d->note));
            }
        } else if (ui_button_primary(ui, (struct rect){x + w - 110, by, 110, 30}, "Connect")) {
            char why[120];
            int err = attach_saved(row->saved, why, sizeof(why));
            str_copy(d->note, err ? why : "Connected", sizeof(d->note));
        }
        char unc[200];
        str_copy(unc, row->live ? row->live->unc : row->saved->unc, sizeof(unc));
        bool saved = false;
        for (int i = 0; i < d->nsaved; i++)
            saved |= !str_casecmp(d->saved[i].unc, unc);
        if (saved && ui_button(ui, (struct rect){x, by, 150, 30}, "Don't Reconnect")) {
            forget_saved(unc);
            drives_reload(d);
        } else if (!saved && row->live && ui_button(ui, (struct rect){x, by, 150, 30}, "Reconnect at Login")) {
            save_share(row->live);
            drives_reload(d);
        }
    }
    ui_label(ui, (struct rect){x, H - 20, w, 16}, d->note, &font_small, style.secondary, ALIGN_LEFT);
}

static void drives_paint(struct window *w, struct canvas *c)
{
    struct drives_win *d = w->data;
    ui_run(w, &d->st, c, NULL, drives_frame, d);
}

static void drives_event(struct window *w, struct gui_event *e)
{
    struct drives_win *d = w->data;
    ui_run(w, &d->st, NULL, e, drives_frame, d);
}

static void drives_destroy(struct window *w)
{
    struct drives_win *d = w->data;
    kfree(d->saved);
    kfree(d->found);
    kfree(d);
    if (drives_win == w)
        drives_win = NULL;
}

static const struct window_ops drives_ops = {drives_paint, drives_event, NULL, drives_destroy};

static void drives_launch(const char *arg)
{
    if (drives_win && wm_window_alive(drives_win)) {
        wm_show(drives_win);
        return;
    }
    struct drives_win *d = kzalloc(sizeof(*d));
    if (!d)
        return;
    d->saved = kmalloc(sizeof(*d->saved) * MAX_SAVED);
    d->remember = true;
    d->list.zebra = true;
    drives_reload(d);
    if (arg && arg[0])
        ui_text_set(&d->server, arg);
    drives_win = wm_open("Network Drives", ICON_NETDRIVE, 680, 540, &drives_ops, d,
                         WIN_RESIZABLE | WIN_FULLSIZE | WIN_NOTITLE);
    if (!drives_win) {
        kfree(d->saved);
        kfree(d);
        return;
    }
    drives_win->min_w = 520;
    drives_win->min_h = 420;
}

static const struct gui_app smb_app = {
    .name = "Network Drives", .description = "Shared folders of other computers and NAS boxes (SMB)",
    .icon = ICON_NETDRIVE, .launch = drives_launch};
