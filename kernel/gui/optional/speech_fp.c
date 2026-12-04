#include <synth/command.h>
#include <synth/error.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/module.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "../internal.h"
#include "speech/voice.h"

/* The system's own voice (Narrator, `speak`): speech/voice.h makes the sound a sentence at a time, and the desktop's
   ticks feed it to the sound card, so speaking never holds up the screen. */

#define RATE 16000 /* made at this rate, played at the card's */
#define SENTENCE 240

static struct {
    char *queue; /* what is still to be said */
    int16_t *pcm;
    int count;
    uint64_t out; /* card frames made from pcm */
    bool open;
    int card, cap;
    uint64_t quiet_since;
    int speed;
} sp = {.speed = 100};

/* text -> samples at RATE (kmalloc'd), or NULL */
static int16_t *synth(const char *text, int speed, int *count)
{
    *count = 0;
    struct sp_text *t = kmalloc(sizeof(*t));
    struct sp_track *tr = kmalloc(sizeof(*tr));
    int16_t *out = NULL;
    float *f0 = NULL, *pcm = NULL;
    if (!t || !tr)
        goto done;
    sp_text_of(t, text);
    if (!t->n)
        goto done;
    int n = sp_plan(t, tr, RATE, speed);
    f0 = kmalloc((size_t)n * sizeof(float));
    pcm = kmalloc((size_t)n * sizeof(float));
    out = kmalloc((size_t)n * sizeof(int16_t));
    if (!f0 || !pcm || !out) {
        kfree(out);
        out = NULL;
        goto done;
    }
    sp_pitch(t, f0, n, RATE, speed, 110);
    sp_render(tr, f0, pcm, n, RATE);
    for (int i = 0; i < n; i++)
        out[i] = (int16_t)CLAMP((int)(pcm[i] * 32767.0f), -32768, 32767);
    *count = n;
done:
    kfree(pcm);
    kfree(f0);
    kfree(tr);
    kfree(t);
    return out;
}

/* the next sentence of the queue into out; false when there is none */
static bool next_sentence(char *out, size_t cap)
{
    if (!sp.queue || !*sp.queue)
        return false;
    const char *s = sp.queue;
    size_t n = 0, cut = 0;
    while (s[n] && n + 1 < cap && n < SENTENCE) {
        char c = s[n++];
        if ((c == '.' || c == '!' || c == '?') && (s[n] == ' ' || !s[n] || s[n] == '\n')) {
            cut = n;
            break;
        }
        if (c == '\n') {
            cut = n;
            break;
        }
        if (c == ' ')
            cut = n;
    }
    if (!s[n] || !cut)
        cut = n;
    memcpy(out, s, cut);
    out[cut] = 0;
    size_t rest = strlen(s + cut);
    memmove(sp.queue, s + cut, rest + 1);
    return true;
}

static void stop(void)
{
    kfree(sp.queue);
    sp.queue = NULL;
    kfree(sp.pcm);
    sp.pcm = NULL;
    sp.out = 0;
}

static void say(const char *text, bool now)
{
    if (now)
        stop();
    size_t have = sp.queue ? strlen(sp.queue) : 0, add = strlen(text);
    char *q = kmalloc(have + add + 2);
    if (!q)
        return;
    if (have)
        memcpy(q, sp.queue, have);
    if (have && q[have - 1] != '\n')
        q[have++] = '\n';
    memcpy(q + have, text, add + 1);
    kfree(sp.queue);
    sp.queue = q;
}

/* as much of the sentence as the card takes now, from RATE to its rate */
static void push(void)
{
    int16_t buf[256 * 2];
    while (sp.pcm) {
        int space = hal_audio_space(), n = 0;
        if (space <= 0)
            return;
        while (n < 256 && n < space) {
            uint64_t num = sp.out * RATE;
            int at = (int)(num / (uint64_t)sp.card);
            if (at + 1 >= sp.count) {
                kfree(sp.pcm);
                sp.pcm = NULL;
                sp.out = 0;
                break;
            }
            int frac = (int)(num % (uint64_t)sp.card), a = sp.pcm[at], b = sp.pcm[at + 1];
            int v = a + (int)((int64_t)(b - a) * frac / sp.card);
            buf[n * 2] = buf[n * 2 + 1] = (int16_t)v;
            n++;
            sp.out++;
        }
        if (n)
            hal_audio_write(buf, n);
        if (n < 256)
            return;
    }
}

static int queued(void)
{
    return sp.open ? MAX(0, sp.cap - hal_audio_space()) : 0;
}

static bool busy(void)
{
    return sp.pcm || (sp.queue && *sp.queue) || queued() > 0;
}

/* the desktop's tick: the next sentence is made when the last one is in the card */
static void tick(void)
{
    if (!sp.pcm && sp.queue && *sp.queue) {
        char sentence[SENTENCE + 8];
        while (!sp.pcm && next_sentence(sentence, sizeof(sentence)))
            sp.pcm = synth(sentence, sp.speed, &sp.count);
        if (sp.pcm && !sp.open) {
            int r = hal_audio_open(RATE);
            if (r <= 0) { /* no sound card: the words are dropped (the captions still show them) */
                stop();
                return;
            }
            sp.open = true;
            sp.card = r;
            sp.cap = MAX(hal_audio_space(), 1);
        }
        sp.out = 0;
    }
    if (sp.pcm) {
        push();
        sp.quiet_since = hal_ticks_ms();
    } else if (sp.open && queued() <= 0 && hal_ticks_ms() - sp.quiet_since > 2000) {
        hal_audio_close();
        sp.open = false;
    }
}

static void set_speed(int percent)
{
    sp.speed = CLAMP(percent, 50, 300);
}

static const struct speech_service service = {say, stop, busy, set_speed};

static void write_wav(const char *path, const int16_t *pcm, int n)
{
    size_t bytes = (size_t)n * 2;
    uint8_t *f = kmalloc(44 + bytes);
    if (!f)
        return;
    uint32_t head[11] = {0x46464952, (uint32_t)(36 + bytes), 0x45564157, 0x20746d66, 16, 1u | 1u << 16, RATE,
                         RATE * 2, 2u | 16u << 16, 0x61746164, (uint32_t)bytes};
    memcpy(f, head, 44);
    memcpy(f + 44, pcm, bytes);
    vfs_write_all(path, f, 44 + bytes);
    kfree(f);
}

COMMAND(speak, NULL, "system", "speak [--sounds] [--rate PERCENT] [-o FILE.wav] TEXT",
        "say TEXT with the system's voice (the Narrator's); --sounds prints what it says, -o writes a sound file")
{
    bool sounds = false;
    const char *out = NULL;
    int speed = sp.speed, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--sounds"))
            sounds = true;
        else if (!strcmp(argv[i], "--rate") && i + 1 < argc)
            speed = CLAMP((int)str_to_long(argv[++i], NULL, 10), 50, 300);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc)
            out = argv[++i];
        else
            return sh_error(sh, "speak", "usage: speak [--sounds] [--rate PERCENT] [-o FILE.wav] TEXT");
    }
    char text[1024];
    text[0] = 0;
    for (; i < argc; i++) {
        if (text[0])
            str_append(text, " ", sizeof(text));
        str_append(text, argv[i], sizeof(text));
    }
    if (!text[0])
        return sh_error(sh, "speak", "nothing to say");
    if (sounds) {
        struct sp_text *t = kmalloc(sizeof(*t));
        if (!t)
            return sh_error(sh, "speak", "%s", err_str(E_NOMEM));
        sp_text_of(t, text);
        for (int k = 0; k < t->n; k++)
            sh_printf(sh, "%s%s", k && (t->u[k].flags & SP_WORD) ? " | " : k ? " " : "", sp_sounds[t->u[k].ph].name);
        sh_printf(sh, "\n");
        kfree(t);
        return 0;
    }
    if (out) {
        char path[160];
        sh_resolve(sh, out, path, sizeof(path));
        int n;
        int16_t *pcm = synth(text, speed, &n);
        if (!pcm)
            return sh_error(sh, "speak", "%s", err_str(E_NOMEM));
        write_wav(path, pcm, n);
        kfree(pcm);
        sh_printf(sh, "%s: %d.%d s\n", path, n / RATE, n % RATE * 10 / RATE);
        return 0;
    }
    int keep = sp.speed;
    sp.speed = speed;
    say(text, true);
    if (gui_active()) /* the desktop's ticks say it */
        return 0;
    while (busy()) { /* no desktop: said here and now */
        tick();
        hal_sleep_ms(10);
    }
    sp.speed = keep;
    return 0;
}

static const struct command *const commands[] = {&cmddef_speak};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, "speech", &service};
GUI_APP_FULL(NULL, tick, &ext);
