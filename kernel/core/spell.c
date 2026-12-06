/* Spelling: a word list loaded on first use into one block of memory, with an open-addressing hash of the words'
   offsets. A word is right when it is in the list as written, or, written with a capital at the start (a sentence) or
   in all capitals, in lowercase; "'s" at the end is taken off. Suggestions are the known words one edit away: a
   doubled letter typed once, two letters swapped, a letter added, left out or changed, in that order, and the ones
   that keep the first letter first. */
#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/shell.h>
#include <synth/spell.h>
#include <synth/string.h>
#include <synth/vfs.h>

#define DICT_PATH "/system/dict/en.dic"
#define USER_PATH "/home/etc/words.txt"
#define MAX_WORD 47

static char *words;       /* the words, each ending in 0 */
static size_t words_len, words_cap;
static uint32_t *table;   /* offsets + 1 into words; 0 is empty */
static uint32_t table_size, table_used;
static bool tried;

static uint32_t hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static bool find(const char *s, size_t n)
{
    if (!table || !n || n > MAX_WORD)
        return false;
    for (uint32_t i = hash(s, n) & (table_size - 1);; i = (i + 1) & (table_size - 1)) {
        uint32_t at = table[i];
        if (!at)
            return false;
        const char *w = words + at - 1;
        if (!memcmp(w, s, n) && !w[n])
            return true;
    }
}

static bool add(const char *s, size_t n)
{
    if (!n || n > MAX_WORD || find(s, n) || table_used * 4 >= table_size * 3)
        return false;
    if (words_len + n + 1 > words_cap) {
        size_t cap = words_len + n + 4096; /* words added one at a time: a little at a time, memory is short */
        char *grown = krealloc(words, cap);
        if (!grown)
            return false;
        words = grown;
        words_cap = cap;
    }
    memcpy(words + words_len, s, n);
    words[words_len + n] = 0;
    uint32_t i = hash(s, n) & (table_size - 1);
    while (table[i])
        i = (i + 1) & (table_size - 1);
    table[i] = (uint32_t)words_len + 1;
    words_len += n + 1;
    table_used++;
    return true;
}

static void load_user(void)
{
    char *data;
    size_t size;
    if (vfs_read_all(USER_PATH, &data, &size))
        return;
    for (size_t i = 0, start = 0; i <= size; i++)
        if (i == size || data[i] == '\n' || data[i] == '\r') {
            if (i > start)
                add(data + start, i - start);
            start = i + 1;
        }
    kfree(data);
}

static bool load(void)
{
    if (table || tried)
        return table != NULL;
    tried = true;
    char *data;
    size_t size;
    if (vfs_read_all(DICT_PATH, &data, &size))
        return false;
    if (size < 9 || memcmp(data, "SYNDICT1\n", 9)) {
        kfree(data);
        return false;
    }
    uint32_t count = 0;
    size_t full = 0, prev_len = 0; /* the words written out: their room is taken at once */
    for (size_t i = 9; i < size;) {
        size_t len = (uint8_t)data[i++];
        len = MIN(len, prev_len);
        while (i < size && data[i] != '\n') {
            i++;
            len++;
        }
        i++;
        count++;
        full += len + 1;
        prev_len = len;
    }
    table_size = 1024;
    while (table_size < (count + 4096) * 2)
        table_size *= 2;
    table = kzalloc(sizeof(*table) * table_size);
    words_cap = full + 8192;
    words = kmalloc(words_cap);
    if (!table || !words) {
        kfree(table);
        kfree(words);
        kfree(data);
        table = NULL;
        words = NULL;
        return false;
    }
    char word[64];
    size_t prev = 0;
    for (size_t i = 9; i < size;) {
        size_t shared = (uint8_t)data[i++]; /* not inside MIN: it reads its arguments twice */
        size_t n = MIN(shared, prev);
        while (i < size && data[i] != '\n' && n < sizeof(word) - 1)
            word[n++] = data[i++];
        i++;
        add(word, n);
        prev = n;
    }
    kfree(data);
    load_user();
    return true;
}

static bool off;

bool spell_enabled(void)
{
    return !off;
}

static void get_spell(char *buf, size_t cap)
{
    str_copy(buf, off ? "off" : "on", cap);
}

static int set_spell(struct shell *sh, const char *value)
{
    UNUSED(sh);
    bool on;
    int err = setting_flag(value, &on);
    if (!err)
        off = !on;
    return err;
}

static const struct setting s_spell = {"spellcheck", "on|off", "underline misspelled words in text fields", get_spell,
                                       set_spell};
SETTING(s_spell);

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static bool letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool spell_ok(const char *word, size_t n)
{
    while (n && word[n - 1] == '\'')
        n--;
    while (n && word[0] == '\'') {
        word++;
        n--;
    }
    if (n >= 2 && word[n - 2] == '\'' && lower(word[n - 1]) == 's')
        n -= 2;
    if (n < 2 || n > MAX_WORD)
        return true;
    bool caps = true;
    for (size_t i = 0; i < n; i++) {
        if (!letter(word[i]) && word[i] != '\'')
            return true; /* another alphabet, digits: not checked */
        if (word[i] >= 'a' && word[i] <= 'z')
            caps = false;
    }
    if (caps || !load())
        return true; /* all capitals: an abbreviation */
    if (find(word, n))
        return true;
    char low[MAX_WORD + 1];
    for (size_t i = 0; i < n; i++)
        low[i] = lower(word[i]);
    return word[0] >= 'A' && word[0] <= 'Z' && find(low, n);
}

static int suggest_add(char out[][48], int count, int max, const char *w, size_t n)
{
    if (count >= max || !find(w, n))
        return count;
    for (int i = 0; i < count; i++)
        if (strlen(out[i]) == n && !memcmp(out[i], w, n))
            return count;
    memcpy(out[count], w, n);
    out[count][n] = 0;
    return count + 1;
}

int spell_suggest(const char *word, size_t n, char out[][48], int max)
{
    if (!n || n > MAX_WORD - 1 || !load())
        return 0;
    char w[MAX_WORD + 2], t[MAX_WORD + 2];
    bool cap = word[0] >= 'A' && word[0] <= 'Z';
    for (size_t i = 0; i < n; i++)
        w[i] = lower(word[i]);
    int count = 0;
    for (size_t i = 1; i < n; i++) { /* a doubled letter typed once: the most common slip */
        memcpy(t, w, i);
        t[i] = w[i];
        memcpy(t + i + 1, w + i, n - i);
        count = suggest_add(out, count, max, t, n + 1);
    }
    /* two passes: edits after the first letter, then the first letter too */
    for (int pass = 0; pass < 2 && count < max; pass++) {
        size_t from = pass ? 0 : 1, to = pass ? 1 : n + 1;
        for (size_t i = from; i + 1 < n && i < to; i++) { /* swapped */
            memcpy(t, w, n);
            t[i] = w[i + 1];
            t[i + 1] = w[i];
            count = suggest_add(out, count, max, t, n);
        }
        for (size_t i = from; i <= n && i < to; i++) /* added */
            for (char c = 'a'; c <= 'z'; c++) {
                memcpy(t, w, i);
                t[i] = c;
                memcpy(t + i + 1, w + i, n - i);
                count = suggest_add(out, count, max, t, n + 1);
            }
        for (size_t i = from; i < n && i < to; i++) { /* left out */
            memcpy(t, w, i);
            memcpy(t + i, w + i + 1, n - i - 1);
            count = suggest_add(out, count, max, t, n - 1);
        }
        for (size_t i = from; i < n && i < to; i++) /* changed */
            for (char c = 'a'; c <= 'z'; c++) {
                if (c == w[i])
                    continue;
                memcpy(t, w, n);
                t[i] = c;
                count = suggest_add(out, count, max, t, n);
            }
    }
    for (int i = 0; cap && i < count; i++)
        out[i][0] = (char)(out[i][0] >= 'a' && out[i][0] <= 'z' ? out[i][0] - 32 : out[i][0]);
    return count;
}

int spell_learn(const char *word, size_t n)
{
    if (!n || n > MAX_WORD)
        return E_INVAL;
    load();
    if (table)
        add(word, n);
    char *data = NULL, *both;
    size_t size = 0;
    vfs_read_all(USER_PATH, &data, &size);
    both = kmalloc(size + n + 2);
    if (!both) {
        kfree(data);
        return E_NOMEM;
    }
    if (size)
        memcpy(both, data, size);
    if (size && both[size - 1] != '\n')
        both[size++] = '\n';
    memcpy(both + size, word, n);
    both[size + n] = '\n';
    vfs_mkdirs("/home/etc");
    int err = vfs_write_all(USER_PATH, both, size + n + 1);
    kfree(data);
    kfree(both);
    return err;
}

bool spell_next_word(const char *text, size_t len, size_t *at, size_t *start, size_t *n)
{
    size_t i = *at;
    for (;;) {
        while (i < len && !letter(text[i]) && !((uint8_t)text[i] & 0x80))
            i++;
        if (i >= len)
            return false;
        size_t s = i;
        bool other = false; /* digits, other alphabets, _ (code), @ and / (addresses): skipped */
        while (i < len && (letter(text[i]) || text[i] == '\'' || ((uint8_t)text[i] & 0x80) ||
                           (text[i] >= '0' && text[i] <= '9') || text[i] == '_' || text[i] == '@' ||
                           text[i] == '/' || (text[i] == '.' && i + 1 < len && letter(text[i + 1])))) {
            if (!letter(text[i]) && text[i] != '\'')
                other = true;
            i++;
        }
        if (other)
            continue;
        *at = i;
        *start = s;
        *n = i - s;
        return true;
    }
}

COMMAND(spell, NULL, "text", "spell WORD... | spell add WORD",
        "check the spelling of words and suggest corrections (Settings: config spellcheck on|off)")
{
    if (argc < 2)
        return command_usage(sh, command_find("spell"));
    if (!strcmp(argv[1], "add") && argc > 2) {
        int err = spell_learn(argv[2], strlen(argv[2]));
        if (err)
            return sh_error(sh, "spell", "%s", err_str(err));
        sh_printf(sh, "%s added to your words\n", argv[2]);
        return 0;
    }
    if (!load())
        return sh_error(sh, "spell", "no dictionary (" DICT_PATH ")");
    int wrong = 0;
    for (int i = 1; i < argc; i++) {
        size_t at = 0, s, n, len = strlen(argv[i]);
        while (spell_next_word(argv[i], len, &at, &s, &n)) {
            if (spell_ok(argv[i] + s, n))
                continue;
            char sug[5][48];
            int k = spell_suggest(argv[i] + s, n, sug, 5);
            sh_printf(sh, "%.*s: ", (int)n, argv[i] + s);
            for (int j = 0; j < k; j++)
                sh_printf(sh, "%s%s", j ? ", " : "", sug[j]);
            sh_printf(sh, "%s\n", k ? "" : "(no suggestions)");
            wrong++;
        }
    }
    if (!wrong)
        sh_puts(sh, "all spelled right\n");
    return wrong ? 1 : 0;
}
