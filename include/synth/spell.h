#ifndef SYNTH_SPELL_H
#define SYNTH_SPELL_H

#include <synth/types.h>

/* Spelling (kernel/core/spell.c): English words from /system/dict/en.dic (SCOWL) and the user's own in
   /home/etc/words.txt. Words in other alphabets, with digits, or in all capitals are not checked. */

/* true when the word (n bytes, ASCII letters and apostrophes) is spelled right or is not checked */
bool spell_ok(const char *word, size_t n);
/* up to max words close to it, best first; returns how many */
int spell_suggest(const char *word, size_t n, char out[][48], int max);
/* the word is right from now on (kept in /home/etc/words.txt) */
int spell_learn(const char *word, size_t n);
/* the next word of text from *at (bytes), its start and length; false at the end */
bool spell_next_word(const char *text, size_t len, size_t *at, size_t *start, size_t *n);
/* whether text fields underline misspelled words (setting spellcheck) */
bool spell_enabled(void);

#endif
