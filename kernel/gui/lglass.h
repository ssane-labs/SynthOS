/* Liquid Glass: the look and motion of the Liquid Glass UI kit (github.com/bilalgursen/liquid-glass, MIT,
   Copyright (c) 2026 Bilal Abdullah Gürşen), ported from its WebGL engine (engine.ts) to the compositor.

   The kit shades every glass with one fragment shader. Here the same formulas are worked out once per glass
   size and state into tables (lglass_fp.c, in floating point), and the pixels are then shaded from those
   tables in integers on every processor (glass.c). What the tables hold, by the distance in from the rim:
   the bend of the backdrop towards the middle, the rim light, the fresnel, the three bands of inner shading,
   the warm caustic and the hairline; by row and column: the top reflection and the rim light's fall. */
#ifndef SYNTH_GUI_LGLASS_H
#define SYNTH_GUI_LGLASS_H

#include <stdbool.h>
#include <stdint.h>

#define LG_ONE 4096

enum lg_mode {
    LG_OFF,
    LG_CLEAR,   /* GlassButton material="clear": bends and frosts what lies behind, full light */
    LG_TINTED,  /* GlassButton material="tinted": its own colour, thinning towards the rim, full light */
    LG_CARD,    /* GlassCard: the radial bend of the kit's card, a 3 px frost, saturation 1.5, full light */
    LG_SURFACE, /* GlassPopup's surface (menus, popovers, dialogs): a 10 px frost, a 0.3 px line, no light */
};

/* what a glass is made of, from the look and its state */
struct lg_in {
    uint8_t mode;
    bool dark;
    int16_t w, h, radius;
    int16_t press;      /* 0..1000: how far a press has gone (the spring's position) */
    int16_t frost;      /* 0..1000: the tint's cover (the kit's `tint`, 600 for a button) */
    int16_t refraction; /* 1000 = the kit's bend */
    int16_t light;      /* 1000 = the kit's rim light and shading */
    int16_t dispersion; /* 1000 = the kit's colour split */
    int16_t saturation; /* 1000 = as it is */
    int16_t blur;       /* the frost's deviation, 1/100 px */
    int16_t viewport;   /* the card's radial bend is a share of the screen's width */
    uint32_t color;     /* the tint colour (white on a light page, black on a dark one, or the button's) */
    uint32_t surface;   /* what the glass lies on, for tinted glass */
};

struct lg_params {
    struct lg_in in;
    int n;          /* table entries: the distance in from the rim, 1/16 px */
    int32_t *bend;  /* the pull towards the middle, 1/256 px */
    uint16_t *rim;  /* rim line × its strength */
    uint16_t *fres; /* fresnel × its strength */
    uint16_t *ib, *db, *ring;
    uint16_t *caus, *edge, *line;
    uint16_t *top;  /* per row: the falling part of the top reflection */
    uint16_t *fall; /* per row: the rim light's fall away from the middle */
    uint16_t *topx; /* per column: 1 − 0.12 nx */
    int top_base;
    int split;     /* colour split along the bend */
    int frost;     /* cover of the tint colour */
    int frost_mix; /* how much the frosted copy shows over the sharp bend (0: sharp only) */
    int sat;
    int line_alpha;
    uint32_t line_color;
    int radial_reach; /* the card: how far in its bend reaches, 1/16 px */
};

extern uint16_t lg_dim[LG_ONE + 1]; /* k^(1/2.2): the kit darkens linear colour */

/* glass.c's cache of a glass's tables: built again only when what they come from changes */
struct lg_params *lg_build(const struct lg_in *in, struct lg_params *old);
void lg_free(struct lg_params *p);

/* The kit's damped spring (stepSpring): omega in 1/100 rad/s, zeta in 1/1000. Position and speed in 1/65536.
   Returns true while it moves. */
struct lg_spring {
    int32_t x, v;
};
bool lg_spring_step(struct lg_spring *s, int target, int omega, int zeta, int dt_ms);
int lg_spring_at(int ms, int omega, int zeta); /* from 0 towards 1, ×1000 */

/* the light of a press (GLOW): exp(−r²) for r² in 1/256 up to 4, and a level lifted by a glow g (×0.25,
   0..15) as the shader does, level^(1/(1+g)); filled by lg_build */
extern uint16_t lg_glow_tab[1025];
extern uint8_t lg_lift[16][256];

/* SPRINGS in engine.ts, omega ×100 and zeta ×1000 */
#define LG_PRESS 1600, 600
#define LG_HOVER_X 1700, 420
#define LG_HOVER_Y 1200, 340
#define LG_MENU_OPEN 668, 820   /* MENU.open 0.94 s, bounce 0.18: omega 2π/0.94 */
#define LG_MENU_CLOSE 1122, 900 /* MENU.close 0.56 s, bounce 0.1 */

#endif
