/* A small speaking voice for the screen reader: text -> sounds (rules.h) -> a formant synthesizer in the manner of
   Klatt's (1980): a glottal source and noise through a cascade of resonators for vowels and the like, noise through
   one resonator of its own for S, SH, F and the bursts of P, T, K. Robotic, but it starts at once, needs no model
   and runs on any computer; the Assistant's neural voice is there for reading long text well.
   Kept free of the kernel (only the sp_host_* calls below) so tests can run it on the build machine. */

#include "rules.h"

/* ---- the sounds ---- */

enum sp_kind { K_VOWEL, K_NASAL, K_LIQUID, K_FRIC, K_STOP, K_AFFR, K_ASP, K_PAUSE };

enum {
    P_IY, P_IH, P_EY, P_EH, P_AE, P_AA, P_AO, P_OW, P_UH, P_UW, P_AH, P_AX, P_ER, P_AY, P_AW, P_OY,
    P_P, P_B, P_T, P_D, P_K, P_G, P_F, P_V, P_TH, P_DH, P_S, P_Z, P_SH, P_ZH, P_HH, P_M, P_N, P_NG,
    P_L, P_R, P_W, P_Y, P_CH, P_JH, P_PAUSE, P_COUNT
};

struct sp_sound {
    char name[3];
    uint8_t kind;
    uint8_t voiced;
    uint8_t place;       /* 0 none, 1 lips, 2 teeth ridge, 3 palate, 4 velum: where formants bend to */
    uint16_t ms;         /* length at the normal rate */
    uint16_t f[3], g[3]; /* formants; g: where a diphthong glides to (0: it does not) */
    uint16_t fn, bn;     /* the noise's resonance and bandwidth */
    uint8_t an;          /* the noise's strength, of 100 */
};

static const struct sp_sound sp_sounds[P_COUNT] = {
    [P_IY] = {"IY", K_VOWEL, 1, 0, 120, {280, 2250, 2900}, {0}, 0, 0, 0},
    [P_IH] = {"IH", K_VOWEL, 1, 0, 85, {400, 1920, 2560}, {0}, 0, 0, 0},
    [P_EY] = {"EY", K_VOWEL, 1, 0, 150, {480, 1760, 2500}, {330, 2200, 2750}, 0, 0, 0},
    [P_EH] = {"EH", K_VOWEL, 1, 0, 95, {550, 1770, 2490}, {0}, 0, 0, 0},
    [P_AE] = {"AE", K_VOWEL, 1, 0, 130, {680, 1660, 2410}, {0}, 0, 0, 0},
    [P_AA] = {"AA", K_VOWEL, 1, 0, 130, {720, 1100, 2450}, {0}, 0, 0, 0},
    [P_AO] = {"AO", K_VOWEL, 1, 0, 130, {580, 880, 2410}, {0}, 0, 0, 0},
    [P_OW] = {"OW", K_VOWEL, 1, 0, 140, {540, 1050, 2350}, {400, 800, 2250}, 0, 0, 0},
    [P_UH] = {"UH", K_VOWEL, 1, 0, 85, {450, 1050, 2250}, {0}, 0, 0, 0},
    [P_UW] = {"UW", K_VOWEL, 1, 0, 120, {320, 900, 2250}, {0}, 0, 0, 0},
    [P_AH] = {"AH", K_VOWEL, 1, 0, 90, {620, 1200, 2450}, {0}, 0, 0, 0},
    [P_AX] = {"AX", K_VOWEL, 1, 0, 55, {500, 1450, 2480}, {0}, 0, 0, 0},
    [P_ER] = {"ER", K_VOWEL, 1, 0, 120, {470, 1350, 1700}, {0}, 0, 0, 0},
    [P_AY] = {"AY", K_VOWEL, 1, 0, 170, {720, 1150, 2450}, {420, 1950, 2600}, 0, 0, 0},
    [P_AW] = {"AW", K_VOWEL, 1, 0, 170, {720, 1150, 2450}, {450, 850, 2300}, 0, 0, 0},
    [P_OY] = {"OY", K_VOWEL, 1, 0, 170, {560, 850, 2400}, {420, 1950, 2600}, 0, 0, 0},
    [P_P] = {"P", K_STOP, 0, 1, 70, {250, 900, 2200}, {0}, 1100, 2000, 30},
    [P_B] = {"B", K_STOP, 1, 1, 60, {250, 900, 2200}, {0}, 1100, 2000, 20},
    [P_T] = {"T", K_STOP, 0, 2, 65, {250, 1750, 2700}, {0}, 4200, 2000, 55},
    [P_D] = {"D", K_STOP, 1, 2, 55, {250, 1750, 2700}, {0}, 4000, 2000, 35},
    [P_K] = {"K", K_STOP, 0, 4, 70, {250, 1900, 2500}, {0}, 2100, 1200, 55},
    [P_G] = {"G", K_STOP, 1, 4, 60, {250, 1900, 2500}, {0}, 2000, 1200, 35},
    [P_F] = {"F", K_FRIC, 0, 1, 95, {300, 1100, 2300}, {0}, 5000, 4000, 22},
    [P_V] = {"V", K_FRIC, 1, 1, 60, {300, 1100, 2300}, {0}, 5000, 4000, 14},
    [P_TH] = {"TH", K_FRIC, 0, 2, 95, {300, 1500, 2600}, {0}, 5500, 4000, 16},
    [P_DH] = {"DH", K_FRIC, 1, 2, 50, {300, 1500, 2600}, {0}, 5500, 4000, 10},
    [P_S] = {"S", K_FRIC, 0, 2, 105, {300, 1700, 2700}, {0}, 5500, 1600, 60},
    [P_Z] = {"Z", K_FRIC, 1, 2, 80, {300, 1700, 2700}, {0}, 5500, 1600, 36},
    [P_SH] = {"SH", K_FRIC, 0, 3, 105, {300, 1900, 2500}, {0}, 2800, 1400, 60},
    [P_ZH] = {"ZH", K_FRIC, 1, 3, 80, {300, 1900, 2500}, {0}, 2800, 1400, 36},
    [P_HH] = {"HH", K_ASP, 0, 0, 60, {0}, {0}, 0, 0, 50},
    [P_M] = {"M", K_NASAL, 1, 1, 70, {300, 1100, 2150}, {0}, 0, 0, 0},
    [P_N] = {"N", K_NASAL, 1, 2, 60, {300, 1500, 2500}, {0}, 0, 0, 0},
    [P_NG] = {"NG", K_NASAL, 1, 4, 70, {300, 2000, 2700}, {0}, 0, 0, 0},
    [P_L] = {"L", K_LIQUID, 1, 2, 65, {360, 1050, 2500}, {0}, 0, 0, 0},
    [P_R] = {"R", K_LIQUID, 1, 3, 65, {330, 1080, 1420}, {0}, 0, 0, 0},
    [P_W] = {"W", K_LIQUID, 1, 1, 55, {300, 620, 2150}, {0}, 0, 0, 0},
    [P_Y] = {"Y", K_LIQUID, 1, 3, 55, {270, 2100, 3000}, {0}, 0, 0, 0},
    [P_CH] = {"CH", K_AFFR, 0, 3, 60, {250, 1900, 2500}, {0}, 2900, 1400, 60},
    [P_JH] = {"JH", K_AFFR, 1, 3, 50, {250, 1900, 2500}, {0}, 2900, 1400, 36},
    [P_PAUSE] = {"_", K_PAUSE, 0, 0, 120, {0}, {0}, 0, 0, 0},
};

#define SP_WORD 1u   /* the first sound of a word */
#define SP_ACCENT 2u /* the first vowel of a word: a little higher */
#define SP_ASK 4u    /* the last word of a question: the voice goes up */
#define SP_MAX 1024  /* sounds in one utterance (a sentence) */

struct sp_unit {
    uint8_t ph, flags;
    uint16_t ms;
};

struct sp_text {
    struct sp_unit u[SP_MAX];
    int n;
};

static int sp_find(const char *name, size_t len)
{
    for (int i = 0; i < P_COUNT; i++)
        if (strlen(sp_sounds[i].name) == len && !memcmp(sp_sounds[i].name, name, len))
            return i;
    return -1;
}

/* "B IY" -> sounds */
static void sp_add_sounds(struct sp_text *t, const char *s, unsigned flags)
{
    while (*s) {
        while (*s == ' ')
            s++;
        const char *e = s;
        while (*e && *e != ' ')
            e++;
        int ph = e > s ? sp_find(s, (size_t)(e - s)) : -1;
        if (ph >= 0 && t->n < SP_MAX) {
            t->u[t->n].ph = (uint8_t)ph;
            t->u[t->n].flags = (uint8_t)flags;
            t->u[t->n].ms = sp_sounds[ph].ms;
            t->n++;
            flags &= ~SP_WORD;
        }
        s = e;
    }
}

static void sp_pause(struct sp_text *t, int ms)
{
    if (!t->n || t->u[t->n - 1].ph == P_PAUSE) { /* pauses do not pile up */
        if (t->n && t->u[t->n - 1].ms < ms)
            t->u[t->n - 1].ms = (uint16_t)ms;
        return;
    }
    if (t->n < SP_MAX)
        t->u[t->n++] = (struct sp_unit){P_PAUSE, 0, (uint16_t)ms};
}

/* ---- letters to sounds ---- */

static bool sp_vowel(char c)
{
    return c == 'A' || c == 'E' || c == 'I' || c == 'O' || c == 'U' || c == 'Y';
}

static bool sp_letter(char c)
{
    return c >= 'A' && c <= 'Z';
}

static bool sp_consonant(char c)
{
    return sp_letter(c) && !sp_vowel(c);
}

static bool sp_in(char c, const char *set)
{
    return c && strchr(set, c);
}

/* the left context, read right to left from w[at - 1] */
static bool sp_left(const char *w, int at, const char *ctx)
{
    for (int k = (int)strlen(ctx) - 1; k >= 0; k--) {
        char c = ctx[k], x = at > 0 ? w[at - 1] : ' ';
        switch (c) {
        case ' ':
            if (sp_letter(x))
                return false;
            break;
        case '#':
            if (!sp_vowel(x))
                return false;
            at--;
            while (at > 0 && sp_vowel(w[at - 1]))
                at--;
            continue;
        case ':':
            while (at > 0 && sp_consonant(w[at - 1]))
                at--;
            continue;
        case '^':
            if (!sp_consonant(x))
                return false;
            break;
        case '.':
            if (!sp_in(x, "BDVGJLMNRWZ"))
                return false;
            break;
        case '+':
            if (!sp_in(x, "EIY"))
                return false;
            break;
        case '&':
            if (sp_in(x, "SCGZXJ"))
                break;
            if (x == 'H' && at > 1 && (w[at - 2] == 'C' || w[at - 2] == 'S')) {
                at--;
                break;
            }
            return false;
        case '@':
            if (sp_in(x, "TSRDLZNJ"))
                break;
            if (x == 'H' && at > 1 && sp_in(w[at - 2], "TCS")) {
                at--;
                break;
            }
            return false;
        default:
            if (x != c)
                return false;
        }
        at--;
    }
    return true;
}

/* the right context, from w[at] on */
static bool sp_right(const char *w, int at, const char *ctx)
{
    int len = (int)strlen(w);
    for (const char *p = ctx; *p; p++) {
        char c = *p, x = at < len ? w[at] : ' ';
        switch (c) {
        case ' ':
            if (sp_letter(x))
                return false;
            break;
        case '#':
            if (!sp_vowel(x))
                return false;
            while (at + 1 < len && sp_vowel(w[at + 1]))
                at++;
            break;
        case ':':
            while (at < len && sp_consonant(w[at]))
                at++;
            continue;
        case '^':
            if (!sp_consonant(x))
                return false;
            break;
        case '.':
            if (!sp_in(x, "BDVGJLMNRWZ"))
                return false;
            break;
        case '+':
            if (!sp_in(x, "EIY"))
                return false;
            break;
        case '%': { /* E, ER, ES, ED, ING, ELY at the end */
            static const char *const suffixes[] = {"ING", "ELY", "ER", "ES", "ED", "E"};
            bool found = false;
            for (int s = 0; s < 6 && !found; s++) {
                int n = (int)strlen(suffixes[s]);
                if (at + n <= len && !memcmp(w + at, suffixes[s], (size_t)n) && !sp_letter(at + n < len ? w[at + n] : ' ')) {
                    at += n;
                    found = true;
                }
            }
            if (!found)
                return false;
            continue;
        }
        default:
            if (x != c)
                return false;
        }
        at++;
    }
    return true;
}

/* one word in capitals -> its sounds */
static void sp_word(struct sp_text *t, const char *w, unsigned flags)
{
    for (size_t i = 0; i < ARRAY_SIZE(lts_words); i++)
        if (!strcmp(lts_words[i].word, w)) {
            sp_add_sounds(t, lts_words[i].sounds, flags);
            return;
        }
    int len = (int)strlen(w);
    if (len == 1) {
        sp_add_sounds(t, lts_letters[w[0] - 'A'], flags);
        return;
    }
    for (int at = 0; at < len;) {
        bool done = false;
        for (size_t r = 0; r < ARRAY_SIZE(lts_rules) && !done; r++) {
            const struct lts_rule *rule = &lts_rules[r];
            int n = (int)strlen(rule->match);
            if (rule->match[0] != w[at] || at + n > len || memcmp(w + at, rule->match, (size_t)n))
                continue;
            if (!sp_left(w, at, rule->left) || !sp_right(w, at + n, rule->right))
                continue;
            int before = t->n;
            sp_add_sounds(t, rule->sounds, flags);
            if (t->n > before)
                flags &= ~SP_WORD;
            at += n;
            done = true;
        }
        if (!done)
            at++; /* a letter no rule knows (an apostrophe): passed over */
    }
}

/* ---- numbers ---- */

static const char *const sp_ones[] = {"zero",    "one",     "two",       "three",    "four",    "five",    "six",
                                      "seven",   "eight",   "nine",      "ten",      "eleven",  "twelve",  "thirteen",
                                      "fourteen", "fifteen", "sixteen",  "seventeen", "eighteen", "nineteen"};
static const char *const sp_tens[] = {"", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"};

static void sp_say_words(struct sp_text *t, const char *text);

static void sp_number_below_1000(struct sp_text *t, unsigned v)
{
    if (v >= 100) {
        sp_say_words(t, sp_ones[v / 100]);
        sp_say_words(t, "hundred");
        v %= 100;
        if (!v)
            return;
    }
    if (v >= 20) {
        sp_say_words(t, sp_tens[v / 10]);
        if (v % 10)
            sp_say_words(t, sp_ones[v % 10]);
    } else {
        sp_say_words(t, sp_ones[v]);
    }
}

static void sp_number(struct sp_text *t, const char *digits, int n)
{
    if (n > 9 || (n > 1 && digits[0] == '0')) { /* long numbers and 007: digit by digit */
        for (int i = 0; i < n; i++)
            sp_say_words(t, sp_ones[digits[i] - '0']);
        return;
    }
    unsigned v = 0;
    for (int i = 0; i < n; i++)
        v = v * 10 + (unsigned)(digits[i] - '0');
    if (!v) {
        sp_say_words(t, "zero");
        return;
    }
    static const char *const big[] = {"million", "thousand", ""};
    static const unsigned scale[] = {1000000, 1000, 1};
    for (int s = 0; s < 3; s++)
        if (v >= scale[s]) {
            sp_number_below_1000(t, v / scale[s]);
            if (*big[s])
                sp_say_words(t, big[s]);
            v %= scale[s];
        }
}

/* ---- text -> sounds ---- */

/* Russian letters say themselves (the alphabet is close to its sounds) */
static const char *sp_cyrillic(uint32_t cp)
{
    static const char *const lower[32] = {"AA", "B",  "V",  "G",  "D",    "Y EH", "ZH", "Z",  "IY", "Y",  "K",
                                          "L",  "M",  "N",  "AO", "P",    "R",    "S",  "T",  "UW", "F",  "HH",
                                          "T S", "CH", "SH", "SH", "",    "IH",   "",   "EH", "Y UW", "Y AA"};
    if (cp >= 0x410 && cp <= 0x42f)
        return lower[cp - 0x410];
    if (cp >= 0x430 && cp <= 0x44f)
        return lower[cp - 0x430];
    if (cp == 0x401 || cp == 0x451)
        return "Y AO";
    return NULL;
}

static uint32_t sp_utf8(const char **ps)
{
    const uint8_t *s = (const uint8_t *)*ps;
    uint32_t c = *s++;
    if (c >= 0xc0 && c < 0xe0 && (*s & 0xc0) == 0x80)
        c = (c & 0x1f) << 6 | (*s++ & 0x3f);
    else if (c >= 0xe0 && c < 0xf0 && (s[0] & 0xc0) == 0x80 && (s[1] & 0xc0) == 0x80) {
        c = (c & 0x0f) << 12 | (uint32_t)(s[0] & 0x3f) << 6 | (s[1] & 0x3f);
        s += 2;
    } else if (c >= 0x80) {
        while ((*s & 0xc0) == 0x80)
            s++;
        c = '?';
    }
    *ps = (const char *)s;
    return c;
}

static void sp_say_words(struct sp_text *t, const char *text)
{
    const char *s = text;
    while (*s) {
        const char *at = s;
        uint32_t c = sp_utf8(&s);
        if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') { /* a word */
            char w[48];
            int n = 0, upper = 0, vowels = 0;
            s = at;
            while (*s && (((*s | 0x20) >= 'a' && (*s | 0x20) <= 'z') || (*s == '\'' && n))) {
                char ch = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
                upper += *s >= 'A' && *s <= 'Z';
                vowels += sp_in(ch, "AEIOUY") ? 1 : 0;
                if (n < (int)sizeof(w) - 1)
                    w[n++] = ch;
                s++;
            }
            w[n] = 0;
            /* "USB", "PDF": spelled; a camel-case word is not cut */
            if ((n >= 2 && n <= 4 && upper == n && (!vowels || n <= 3)) || (n > 1 && !vowels)) {
                for (int i = 0; i < n; i++)
                    if (sp_letter(w[i]))
                        sp_add_sounds(t, lts_letters[w[i] - 'A'], SP_WORD | (i == 0 ? SP_ACCENT : 0));
            } else {
                sp_word(t, w, SP_WORD);
            }
        } else if (c >= '0' && c <= '9') {
            s = at;
            while (*s >= '0' && *s <= '9')
                s++;
            sp_number(t, at, (int)(s - at));
        } else if (sp_cyrillic(c)) {
            bool first = true;
            s = at;
            for (;;) {
                const char *p = s;
                uint32_t k = sp_utf8(&p);
                const char *snd = sp_cyrillic(k);
                if (!snd)
                    break;
                sp_add_sounds(t, snd, first ? SP_WORD : 0);
                first = false;
                s = p;
            }
        } else if (c == ',' || c == ';' || c == ':' || c == '(' || c == ')' || c == '\n') {
            sp_pause(t, 150);
        } else if (c == '.' || c == '!' || c == '?') {
            if (c == '?') /* the last word goes up */
                for (int i = t->n - 1; i >= 0 && t->u[i].ph != P_PAUSE; i--) {
                    t->u[i].flags |= SP_ASK;
                    if (t->u[i].flags & SP_WORD)
                        break;
                }
            sp_pause(t, 300);
        } else if (c == '&') {
            sp_say_words(t, "and");
        } else if (c == '@') {
            sp_say_words(t, "at");
        } else if (c == '%') {
            sp_say_words(t, "percent");
        } else if (c == '+') {
            sp_say_words(t, "plus");
        } else if (c == '=') {
            sp_say_words(t, "equals");
        }
    }
}

/* the first vowel of each word carries the word's accent */
static void sp_accent(struct sp_text *t)
{
    bool want = false;
    for (int i = 0; i < t->n; i++) {
        if (t->u[i].flags & SP_WORD)
            want = true;
        if (want && sp_sounds[t->u[i].ph].kind == K_VOWEL) {
            t->u[i].flags |= SP_ACCENT;
            want = false;
        }
    }
}

static void sp_text_of(struct sp_text *t, const char *text)
{
    t->n = 0;
    sp_say_words(t, text);
    sp_accent(t);
    while (t->n && t->u[t->n - 1].ph == P_PAUSE)
        t->n--;
}

/* ---- the synthesizer (floats: this file is built with them) ---- */

static float sp_cos(float x) /* cos for |x| up to a few pi */
{
    const float pi = 3.14159265f;
    while (x > pi)
        x -= 2 * pi;
    while (x < -pi)
        x += 2 * pi;
    float x2 = x * x;
    return 1 - x2 / 2 * (1 - x2 / 12 * (1 - x2 / 30 * (1 - x2 / 56 * (1 - x2 / 90))));
}

static float sp_exp(float x) /* e^x for x in about -10..0 */
{
    int k = 0;
    while (x < -0.5f) {
        x += 0.5f;
        k++;
    }
    float r = 1 + x * (1 + x / 2 * (1 + x / 3 * (1 + x / 4 * (1 + x / 5))));
    for (; k > 0; k--)
        r *= 0.60653066f; /* e^-0.5 */
    return r;
}

struct sp_res {
    float a, b, c, y1, y2;
};

static void sp_res_set(struct sp_res *r, float f, float bw, float rate)
{
    const float pi = 3.14159265f;
    if (f > rate * 0.45f)
        f = rate * 0.45f;
    r->c = -sp_exp(-2 * pi * bw / rate);
    r->b = 2 * sp_exp(-pi * bw / rate) * sp_cos(2 * pi * f / rate);
    r->a = 1 - r->b - r->c;
}

static float sp_res_run(struct sp_res *r, float x)
{
    float y = r->a * x + r->b * r->y1 + r->c * r->y2;
    r->y2 = r->y1;
    r->y1 = y;
    return y;
}

/* the same poles as a band-pass (no gain at 0 Hz), for noise: S hisses high, it does not rumble */
struct sp_band {
    struct sp_res r;
    float x1, x2;
};

static float sp_band_run(struct sp_band *b, float x)
{
    float in = (x - b->x2) * (1 + b->r.c) * 0.5f; /* zeros at 0 Hz and Nyquist, gain 1 at the peak */
    b->x2 = b->x1;
    b->x1 = x;
    float y = in + b->r.b * b->r.y1 + b->r.c * b->r.y2;
    b->r.y2 = b->r.y1;
    b->r.y1 = y;
    return y;
}

/* what the synthesizer is told at a moment; between two moments it slides */
struct sp_frame {
    float f[3], av, af, ah, fn, bn;
};

#define SP_KEYS (SP_MAX * 4)

struct sp_track {
    int t[SP_KEYS]; /* in samples */
    struct sp_frame k[SP_KEYS];
    int n;
};

static void sp_key(struct sp_track *tr, int t, const struct sp_frame *f)
{
    if (tr->n && t <= tr->t[tr->n - 1])
        t = tr->t[tr->n - 1] + 1;
    if (tr->n < SP_KEYS) {
        tr->t[tr->n] = t;
        tr->k[tr->n] = *f;
        tr->n++;
    }
}

/* the vowel or sonorant next to unit i, for the formants a consonant bends toward */
static const struct sp_sound *sp_neighbour(const struct sp_text *t, int i)
{
    for (int d = 1; d < 3; d++) {
        if (i + d < t->n && sp_sounds[t->u[i + d].ph].kind == K_VOWEL)
            return &sp_sounds[t->u[i + d].ph];
        if (i - d >= 0 && sp_sounds[t->u[i - d].ph].kind == K_VOWEL)
            return &sp_sounds[t->u[i - d].ph];
    }
    return &sp_sounds[P_AX];
}

/* where a consonant's formants are: its place's locus pulled toward the vowel beside it */
static void sp_locus(const struct sp_text *t, int i, float f[3])
{
    const struct sp_sound *s = &sp_sounds[t->u[i].ph], *v = sp_neighbour(t, i);
    static const float f2[5] = {0, 850, 1750, 2150, 0};
    float l2 = s->place == 4 ? (v->f[1] > 1500 ? 2300.0f : 1500.0f) : s->place ? f2[s->place] : (float)v->f[1];
    f[0] = 280;
    f[1] = l2 + ((float)v->f[1] - l2) * 0.25f;
    f[2] = (float)s->f[2] * 0.6f + (float)v->f[2] * 0.4f;
}

/* the sounds -> moments, at rate samples a second; speed in percent */
static int sp_plan(const struct sp_text *t, struct sp_track *tr, float rate, int speed)
{
    tr->n = 0;
    float per_ms = rate / 1000.0f * 100.0f / (float)(speed > 0 ? speed : 100);
    int at = (int)(20 * per_ms);
    struct sp_frame quiet = {{500, 1500, 2500}, 0, 0, 0, 3000, 1000};
    sp_key(tr, 0, &quiet);
    for (int i = 0; i < t->n; i++) {
        const struct sp_unit *u = &t->u[i];
        const struct sp_sound *s = &sp_sounds[u->ph];
        float ms = (float)u->ms;
        if (s->kind == K_VOWEL && (u->flags & SP_ACCENT))
            ms *= 1.2f;
        if (i == t->n - 1 || t->u[i + 1].ph == P_PAUSE) /* phrase-final lengthening */
            ms *= 1.3f;
        int len = (int)(ms * per_ms), ramp = (int)(12 * per_ms);
        struct sp_frame f = quiet;
        switch (s->kind) {
        case K_PAUSE:
            f = tr->k[tr->n - 1];
            f.av = f.af = f.ah = 0;
            sp_key(tr, at + ramp, &f);
            sp_key(tr, at + len, &f);
            break;
        case K_VOWEL:
        case K_NASAL:
        case K_LIQUID:
            for (int k = 0; k < 3; k++)
                f.f[k] = s->f[k];
            f.av = s->kind == K_VOWEL ? 1.0f : s->kind == K_NASAL ? 0.45f : 0.7f;
            sp_key(tr, at + (s->kind == K_VOWEL ? (int)(30 * per_ms) : ramp), &f);
            if (s->g[0])
                for (int k = 0; k < 3; k++)
                    f.f[k] = s->g[k];
            sp_key(tr, at + len - (s->kind == K_VOWEL ? (int)(15 * per_ms) : ramp / 2), &f);
            break;
        case K_ASP: { /* H: breath through the next vowel's shape */
            const struct sp_sound *v = i + 1 < t->n ? &sp_sounds[t->u[i + 1].ph] : &sp_sounds[P_AX];
            for (int k = 0; k < 3; k++)
                f.f[k] = v->f[k] ? v->f[k] : sp_sounds[P_AX].f[k];
            f.ah = (float)s->an / 100.0f;
            sp_key(tr, at + ramp, &f);
            sp_key(tr, at + len, &f);
            break;
        }
        case K_FRIC:
            sp_locus(t, i, f.f);
            f.av = s->voiced ? 0.35f : 0;
            f.af = (float)s->an / 100.0f;
            f.fn = s->fn;
            f.bn = s->bn;
            sp_key(tr, at + ramp, &f);
            sp_key(tr, at + len - ramp / 2, &f);
            break;
        case K_STOP:
        case K_AFFR: {
            /* the closure: silence (a low hum for B, D, G), then the burst, then breath for P, T, K */
            sp_locus(t, i, f.f);
            f.av = s->voiced ? 0.15f : 0;
            f.f[0] = 200;
            int closure = (int)(len * (s->kind == K_AFFR ? 0.55f : 0.7f));
            sp_key(tr, at + ramp / 2, &f);
            sp_key(tr, at + closure, &f);
            f.af = (float)s->an / 100.0f;
            f.fn = s->fn;
            f.bn = s->bn;
            f.av = s->voiced ? 0.3f : 0;
            int burst = s->kind == K_AFFR ? (int)(70 * per_ms) : (int)(12 * per_ms);
            sp_key(tr, at + closure + (int)(2 * per_ms), &f);
            sp_key(tr, at + closure + burst, &f);
            f.af = 0;
            len = closure + burst;
            if (!s->voiced && i + 1 < t->n && sp_sounds[t->u[i + 1].ph].kind == K_VOWEL) { /* aspiration */
                const struct sp_sound *v = &sp_sounds[t->u[i + 1].ph];
                for (int k = 0; k < 3; k++)
                    f.f[k] = v->f[k];
                f.ah = 0.35f;
                f.av = 0;
                sp_key(tr, at + len + (int)(4 * per_ms), &f);
                len += (int)(40 * per_ms);
                sp_key(tr, at + len, &f);
                f.ah = 0;
            }
            break;
        }
        }
        at += len;
    }
    quiet = tr->k[tr->n - 1];
    quiet.av = quiet.af = quiet.ah = 0;
    sp_key(tr, at + (int)(25 * per_ms), &quiet);
    return at + (int)(60 * per_ms);
}

/* the voice's pitch over the utterance: falling slowly, up on each word's accent and at a question */
static void sp_pitch(const struct sp_text *t, float *f0, int count, float rate, int speed, float base)
{
    float per_ms = rate / 1000.0f * 100.0f / (float)(speed > 0 ? speed : 100);
    int at = (int)(20 * per_ms), n = 0;
    for (int i = 0; i < count; i++)
        f0[i] = 0;
    for (int i = 0; i < t->n; i++) {
        const struct sp_unit *u = &t->u[i];
        float ms = (float)u->ms * (sp_sounds[u->ph].kind == K_VOWEL && (u->flags & SP_ACCENT) ? 1.2f : 1.0f);
        if (i == t->n - 1 || t->u[i + 1].ph == P_PAUSE)
            ms *= 1.3f;
        int len = (int)(ms * per_ms);
        float bump = (u->flags & SP_ACCENT) ? 0.12f : 0, ask = (u->flags & SP_ASK) ? 0.35f : 0;
        for (int k = 0; k < len && at + k < count; k++) {
            float x = (float)k / (float)len;
            f0[at + k] = bump * (1 - x) + ask * x;
        }
        at += len;
        n++;
    }
    for (int i = 0; i < count; i++) {
        float decline = 1.0f - 0.2f * (float)i / (float)(count > 1 ? count : 1);
        f0[i] = base * (decline + f0[i]);
    }
    /* the accents glide rather than jump */
    float s = f0[0];
    for (int i = 0; i < count; i++) {
        s += (f0[i] - s) * (60.0f / rate);
        f0[i] = s;
    }
}

/* the whole utterance into pcm (count samples); returns how many were made */
static int sp_render(const struct sp_track *tr, const float *f0, float *pcm, int count, float rate)
{
    struct sp_res cas[5], tilt = {0};
    struct sp_band fric = {0};
    memset(cas, 0, sizeof(cas));
    sp_res_set(&cas[3], 3300, 250, rate);
    sp_res_set(&cas[4], 3750, 300, rate);
    uint32_t seed = 12345;
    float phase = 0;
    int key = 0;
    const int step = 32; /* the resonators are retuned this often */
    const float fric_gain = 4.0f;
    for (int i = 0; i < count; i++) {
        while (key + 1 < tr->n && tr->t[key + 1] <= i)
            key++;
        struct sp_frame f = tr->k[key];
        if (key + 1 < tr->n) {
            float x = (float)(i - tr->t[key]) / (float)(tr->t[key + 1] - tr->t[key]);
            const struct sp_frame *b = &tr->k[key + 1];
            for (int k = 0; k < 3; k++)
                f.f[k] += (b->f[k] - f.f[k]) * x;
            f.av += (b->av - f.av) * x;
            f.af += (b->af - f.af) * x;
            f.ah += (b->ah - f.ah) * x;
            if (b->fn > 0 && f.fn > 0) {
                f.fn += (b->fn - f.fn) * x;
                f.bn += (b->bn - f.bn) * x;
            } else if (b->fn > 0) {
                f.fn = b->fn;
                f.bn = b->bn;
            }
        }
        if (i % step == 0) {
            static const float bw[3] = {70, 100, 150};
            for (int k = 0; k < 3; k++)
                sp_res_set(&cas[k], f.f[k], bw[k] + f.f[k] * 0.02f, rate);
            if (f.fn > 0)
                sp_res_set(&fric.r, f.fn, f.bn, rate);
            sp_res_set(&tilt, 0, 2500, rate);
        }
        /* the glottis: a pulse each period, the flow's slope (Klatt's KLGLOTT88 shape) */
        phase += f0[i] / rate;
        if (phase >= 1)
            phase -= 1;
        const float open = 0.6f;
        float g = phase < open ? (2 * (phase / open) - 3 * (phase / open) * (phase / open)) : 0;
        g = sp_res_run(&tilt, g);
        seed = seed * 1664525u + 1013904223u;
        float noise = (float)(int32_t)seed / 2147483648.0f;
        float src = f.av * g * 4.0f + f.ah * noise * 0.25f * (phase < open ? 1.0f : 0.6f);
        float y = src;
        for (int k = 0; k < 5; k++)
            y = sp_res_run(&cas[k], y);
        y += sp_band_run(&fric, noise * f.af) * fric_gain;
        pcm[i] = y;
    }
    float peak = 0;
    for (int i = 0; i < count; i++)
        peak = pcm[i] > peak ? pcm[i] : -pcm[i] > peak ? -pcm[i] : peak;
    if (peak > 0)
        for (int i = 0; i < count; i++)
            pcm[i] *= 0.8f / peak;
    return count;
}
