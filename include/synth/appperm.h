#ifndef SYNTH_APPPERM_H
#define SYNTH_APPPERM_H

#include <synth/types.h>

/* What each Windows program may do: for now the network (a firewall by program). A program is allowed until
   it is blocked; the first time it uses the network it is listed, and a notification says so. */

#define APPPERM_NAME 48

struct appperm {
    char program[APPPERM_NAME];
    char what[16];
    bool allow;
};

#ifdef __x86_64__
bool appperm_allowed(const char *program, const char *what);
int appperm_set(const char *program, const char *what, bool allow);
int appperm_list(struct appperm *out, int max);
#else
static inline bool appperm_allowed(const char *program, const char *what)
{
    (void)program;
    (void)what;
    return true;
}
#endif

#endif
