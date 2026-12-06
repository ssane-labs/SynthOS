/* Dictation (Win+H, or `dictate`): what is said is typed where the text cursor is, in any app, Windows programs
   too. It records the way the microphone button does (assistant/voice.h), shows the words so far in a small card
   above the Dock, and when a sentence has ended types it into the window that had the focus when dictation started,
   then listens for the next one. Win+H again, Esc in the card or a pause of more than a few seconds ends it. Saying
   only "new line" or "new paragraph" presses Enter once or twice. */

#define DICT_W 420
#define DICT_H 64

static struct {
    bool on, typed_any;
    struct window *target, *card;
    int16_t *file; /* `dictate FILE`: the sound to write down instead of the microphone */
    uint32_t file_count, file_rate;
    char note[96];
} dict;

static bool dictating(void)
{
    return dict.on;
}

static void dict_paint(struct window *w, struct canvas *c)
{
    UNUSED(w);
    gfx_clear(c, (struct rect){0, 0, c->w, c->h}, 0);
    bool hearing = voice.state == V_HEAR || dict.file;
    uint32_t col = hearing ? style.accent : RGB(240, 70, 70);
    int r = 14 + (hearing ? 0 : voice.level / 12);
    gfx_round(c, (struct rect){32 - r, c->h / 2 - r, 2 * r, 2 * r}, r, col);
    gfx_symbol(c, 22, c->h / 2 - 10, SYM_MIC, 20, RGB(255, 255, 255));
    const char *title = hearing ? "Writing down..." : voice.first_loud ? "Dictating" : "Listening...";
    gfx_text_box(c, (struct rect){60, 10, c->w - 72, 18}, &font_bold, title, style.text, ALIGN_LEFT);
    const char *line = dict.note[0] ? dict.note : voice.partial[0] ? voice.partial : "Speak; Win+H or Esc stops";
    while (gfx_text_width(&font_small, line) > c->w - 72 && *line) /* the end of what was said shows */
        line++;
    gfx_text_box(c, (struct rect){60, 32, c->w - 72, 18}, &font_small, line, style.secondary, ALIGN_LEFT);
}

static void dictate_stop(void);

static void dict_event(struct window *w, struct gui_event *e)
{
    UNUSED(w);
    if (e->type == EV_MOUSE_DOWN || (e->type == EV_KEY && e->key == KEY_ESC)) {
        e->handled = true;
        dictate_stop();
    }
}

static void dict_destroy(struct window *w)
{
    if (dict.card == w)
        dict.card = NULL;
}

static const struct window_ops dict_ops = {dict_paint, dict_event, NULL, dict_destroy};

static void dict_redraw(void)
{
    if (dict.card && wm_window_alive(dict.card))
        wm_invalidate(dict.card);
}

static void dict_card(void)
{
    if (dict.card)
        return;
    struct rect s = wm_screen_rect(0);
    dict.card = wm_popup(s.x + (s.w - DICT_W) / 2, s.y + s.h - DICT_H - 110, DICT_W, DICT_H, &dict_ops, NULL, NULL);
    if (dict.card) {
        dict.card->radius = DICT_H / 2;
        dict.card->flags |= WIN_PASSIVE | WIN_GLASS;
    }
}

static void dictate_stop(void)
{
    if (!dict.on)
        return;
    dict.on = false;
    kfree(dict.file);
    dict.file = NULL;
    if (voice.state == V_RECORD || voice.state == V_HEAR) {
        voice.state = V_OFF;
        mic_close();
    }
    if (dict.card && wm_window_alive(dict.card))
        wm_destroy(dict.card);
    dict.card = NULL;
}

/* types text into the window dictation is for */
static void dict_type(const char *text)
{
    if (!dict.target || !wm_window_alive(dict.target)) {
        gui_set_clipboard(text, strlen(text));
        gui_notify("Dictation", "The window is gone: the text is on the clipboard.");
        return;
    }
    if (wm_focused() != dict.target)
        wm_focus(dict.target);
    char low[24];
    size_t n = 0;
    for (const char *t = text; *t && n < sizeof(low) - 1; t++)
        if (*t != '.' && *t != '!' && *t != ',')
            low[n++] = lower_ascii(*t);
    low[n] = 0;
    if (!strcmp(low, "new line") || !strcmp(low, "new paragraph")) {
        wm_key(KEY_ENTER);
        if (low[4] == 'p')
            wm_key(KEY_ENTER);
        dict.typed_any = false; /* the next sentence starts the line: no space before it */
        wm_render();
        return;
    }
    if (dict.typed_any)
        wm_key(' ');
    ax_type(text);
    dict.typed_any = true;
}

/* voice.h: a sentence was written down (NULL: it could not be) */
static void dictate_heard(const char *text)
{
    if (text && *text)
        dict_type(text);
    else if (!text) {
        str_copy(dict.note, voice.note, sizeof(dict.note));
        gui_notify("Dictation", voice.note[0] ? voice.note : "Nothing was written down");
        dictate_stop();
        return;
    }
    if (dict.on && mic_open(VOICE_MAX_MS)) /* the next sentence */
        voice.state = V_RECORD;
    else
        dictate_stop();
    dict_redraw();
}

/* every tick: the card follows what is heard; a file is written down at once */
static void dictate_tick(void)
{
    if (!dict.on)
        return;
    if (dict.file) {
        dict_redraw();
        wm_render();
        char text[1024];
        int err = ear_load(NULL, text, sizeof(text));
        if (!err)
            err = hear(dict.file, dict.file_count, dict.file_rate, text, sizeof(text), NULL, NULL, NULL);
        kfree(dict.file);
        dict.file = NULL;
        const char *t = text;
        while (*t == ' ')
            t++;
        if (err)
            gui_notify("Dictation", t);
        else
            dict_type(t);
        dict.on = false;
        if (dict.card && wm_window_alive(dict.card))
            wm_destroy(dict.card);
        dict.card = NULL;
        return;
    }
    if (voice.state != V_RECORD && voice.state != V_HEAR) { /* nothing more said: dictation is over */
        dictate_stop();
        return;
    }
    dict_redraw();
}

/* Win+H: starts dictating into the focused window, or stops */
static void dictate_toggle(void)
{
    if (dict.on) {
        if (voice.state == V_RECORD && voice.first_loud)
            voice.state = V_HEAR; /* what was said up to now is still typed */
        else
            dictate_stop();
        dict.on = voice.state == V_HEAR;
        return;
    }
    char path[160];
    if (!ear_loaded && !default_speech(path, sizeof(path))) {
        gui_notify("Dictation", "Speech needs its model: open the Assistant and click the microphone to get it.");
        return;
    }
    if (voice.state == V_RECORD || voice.state == V_HEAR)
        return; /* the assistant is listening */
    if (!mic_open(VOICE_MAX_MS)) {
        gui_notify("Dictation", voice.note);
        return;
    }
    dict = (typeof(dict)){0};
    dict.on = true;
    dict.target = wm_focused();
    voice.state = V_RECORD;
    dict_card();
}

COMMAND(dictate, NULL, "system", "dictate [FILE.wav]",
        "type what is said into the focused window (Win+H); with a file, what is said in it")
{
    if (argc < 2) {
        if (!gui_module_shown("assistant_fp"))
            return sh_error(sh, "dictate", "the Assistant is not installed: get it in the Store");
        dictate_toggle();
        return 0;
    }
    char f[160];
    sh_resolve(sh, argv[1], f, sizeof(f));
    if (!gui_module_shown("assistant_fp")) /* its ticks, which write it down, run only then */
        return sh_error(sh, "dictate", "the Assistant is not installed: get it in the Store");
    if (dict.on)
        return sh_error(sh, "dictate", "dictation is on already");
    dict = (typeof(dict)){0};
    int err = read_sound(f, &dict.file, &dict.file_count, &dict.file_rate);
    if (err)
        return sh_error(sh, "dictate", "%s: %s", f, err_str(err));
    const char *base = strrchr(f, '/');
    ksnprintf(dict.note, sizeof(dict.note), "From %s", base ? base + 1 : f);
    dict.on = true;
    dict.target = wm_focused(); /* this terminal, unless another window is focused before the next tick */
    dict_card();
    return 0;
}
