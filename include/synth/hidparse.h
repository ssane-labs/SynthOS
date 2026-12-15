/* A HID report descriptor read the way Windows' HID parser reads it: the top-level collections, and in each the
   fields of its input, output and feature reports (where their bits are, their usages, ranges and units), the
   link collections nested in it, and each report's length. The class driver (kernel/ntk/hidk.inc) uses it to know
   the collections and the reports that belong to each; hid.dll (kernel/win32/hid.c) builds its preparsed data
   from it, for one collection, and reads and writes reports with it. Plain C: both the 64-bit kernel and the
   32-bit Windows layer include it. */
#ifndef SYNTH_HIDPARSE_H
#define SYNTH_HIDPARSE_H

#include <synth/string.h>
#include <synth/types.h>

#define HIDP_MAX_FIELDS 96
#define HIDP_MAX_NODES 16
#define HIDP_MAX_COLS 4
#define HIDP_MAX_REPORTS 24
#define HIDP_MAX_USAGES 48

enum { HIDP_INPUT, HIDP_OUTPUT, HIDP_FEATURE };

struct hidp_field {
    uint8_t kind;       /* HIDP_INPUT, HIDP_OUTPUT, HIDP_FEATURE */
    uint8_t report_id;  /* 0 when the device numbers no reports */
    uint8_t col;        /* the top-level collection */
    uint8_t bit_size;   /* of one element */
    uint16_t bit_pos;   /* of the first element, after the report's ID byte */
    uint16_t count;     /* elements */
    uint16_t flags;     /* the main item's bits: 1 constant, 2 variable, 4 relative, 0x40 null state */
    uint16_t page;
    uint16_t umin, umax; /* the usage, or the range the elements have in turn (an array: its choices) */
    uint16_t abase;      /* an array's: the choices before this usage entry */
    uint16_t link;       /* the link collection node */
    uint16_t index;      /* its first data index */
    uint8_t is_range, is_button, is_array, string, designator;
    int32_t lmin, lmax, pmin, pmax;
    uint32_t units, unit_exp;
};

struct hidp_node { /* HIDP_LINK_COLLECTION_NODE */
    uint16_t usage, page, parent, children, next, first;
    uint8_t type;
};

struct hidp_report {
    uint8_t kind, id, col;
    uint16_t bits;
};

struct hidp_desc {
    int nfields, nnodes, ncols, nreports;
    bool ids;           /* the device numbers its reports */
    int col;            /* the one collection asked for, else -1 */
    uint16_t indices[3]; /* data indices of each kind */
    struct {
        uint16_t usage, page;
        uint16_t len[3]; /* each kind's longest report, its ID byte included; 0 with none */
    } cols[HIDP_MAX_COLS];
    struct hidp_report reports[HIDP_MAX_REPORTS];
    struct hidp_node nodes[HIDP_MAX_NODES];
    struct hidp_field f[HIDP_MAX_FIELDS];
};

static inline int32_t hidp_signed(uint32_t v, int size)
{
    if (size <= 0 || size >= 32)
        return (int32_t)v;
    return (v >> (size - 1)) & 1 ? (int32_t)(v | ~((1u << size) - 1)) : (int32_t)v;
}

/* the bits of a report, least significant first, at a bit position after the ID byte */
static inline uint32_t hidp_get(const uint8_t *report, size_t len, unsigned pos, unsigned size)
{
    uint32_t v = 0;
    pos += 8;
    for (unsigned i = 0; i < size && i < 32; i++, pos++)
        if (pos / 8 < len && (report[pos / 8] >> (pos % 8) & 1))
            v |= 1u << i;
    return v;
}

static inline void hidp_put(uint8_t *report, size_t len, unsigned pos, unsigned size, uint32_t v)
{
    pos += 8;
    for (unsigned i = 0; i < size && i < 32; i++, pos++)
        if (pos / 8 < len) {
            if (v >> i & 1)
                report[pos / 8] |= (uint8_t)(1u << (pos % 8));
            else
                report[pos / 8] &= (uint8_t)~(1u << (pos % 8));
        }
}

/* the usage the nth element of a variable item has: the usages listed in turn, the last repeated */
struct hidp_usage {
    uint16_t page, min, max;
};

static inline uint16_t hidp_nth(const struct hidp_usage *u, int nu, int n, uint16_t *page)
{
    for (int i = 0; i < nu; i++) {
        int span = u[i].max - u[i].min + 1;
        if (n < span || i == nu - 1) {
            *page = u[i].page;
            return (uint16_t)(u[i].min + (n < span ? n : span - 1));
        }
        n -= span;
    }
    *page = 0;
    return 0;
}

/* the usage entry (a Usage, or a Usage Minimum and Maximum) the nth element takes its usage from */
static inline int hidp_entry(const struct hidp_usage *u, int nu, int n)
{
    for (int i = 0; i < nu; i++) {
        int span = u[i].max - u[i].min + 1;
        if (n < span)
            return i;
        n -= span;
    }
    return nu - 1;
}

static inline struct hidp_report *hidp_report(struct hidp_desc *d, uint8_t kind, uint8_t id, uint8_t col)
{
    for (int i = 0; i < d->nreports; i++)
        if (d->reports[i].kind == kind && d->reports[i].id == id)
            return &d->reports[i];
    if (d->nreports >= HIDP_MAX_REPORTS)
        return NULL;
    struct hidp_report *r = &d->reports[d->nreports++];
    r->kind = kind, r->id = id, r->col = col, r->bits = 0;
    return r;
}

static inline struct hidp_field *hidp_add(struct hidp_desc *d)
{
    if (d->nfields >= HIDP_MAX_FIELDS)
        return NULL;
    struct hidp_field *f = &d->f[d->nfields++];
    memset(f, 0, sizeof(*f));
    return f;
}

/* parses a report descriptor; col >= 0 keeps only that top-level collection's fields and link collections (its
   own node is then node 0). Returns false on a descriptor it cannot read. */
static inline bool hidp_parse(const uint8_t *p, size_t len, int col, struct hidp_desc *d)
{
    struct glob {
        uint16_t page;
        int32_t lmin, lmax, pmin, pmax;
        uint32_t units, unit_exp, size, count;
        uint8_t id;
    } g = {0}, stack[4];
    int sp = 0;
    struct hidp_usage u[HIDP_MAX_USAGES];
    int nu = 0;
    uint32_t umin = 0, umax = 0;
    bool have_min = false, have_max = false;
    uint16_t node_stack[16];
    int depth = 0, top = -1;
    uint8_t string = 0, designator = 0;
    memset(d, 0, sizeof(*d));
    d->col = col;
    for (size_t i = 0; i < len;) {
        uint8_t b = p[i];
        if (b == 0xfe) { /* a long item: skipped */
            if (i + 2 >= len)
                return false;
            i += 3u + p[i + 1];
            continue;
        }
        unsigned n = (b & 3) == 3 ? 4 : b & 3;
        if (i + 1 + n > len)
            return false;
        uint32_t v = 0;
        for (unsigned k = 0; k < n; k++)
            v |= (uint32_t)p[i + 1 + k] << (8 * k);
        int32_t sv = n == 1 ? (int8_t)v : n == 2 ? (int16_t)v : (int32_t)v;
        uint8_t tag = b & 0xfc;
        i += 1 + n;
        bool mine = col < 0 || top == col;
        switch (tag) {
        /* main items */
        case 0x80: case 0x90: case 0xb0: { /* Input, Output, Feature */
            uint8_t kind = tag == 0x80 ? HIDP_INPUT : tag == 0x90 ? HIDP_OUTPUT : HIDP_FEATURE;
            if (have_min || have_max) {
                if (nu < HIDP_MAX_USAGES)
                    u[nu++] = (struct hidp_usage){(uint16_t)(umin >> 16 ? umin >> 16 : g.page), (uint16_t)umin,
                                                  (uint16_t)(have_max ? umax : umin)};
            }
            for (int k = 0; k < nu; k++)
                if (u[k].max < u[k].min)
                    u[k].max = u[k].min;
            struct hidp_report *r = hidp_report(d, kind, g.id, (uint8_t)(top < 0 ? 0 : top));
            if (!r)
                return false;
            uint16_t pos = r->bits;
            r->bits = (uint16_t)(r->bits + g.size * g.count);
            if (top >= 0 && top < HIDP_MAX_COLS) {
                uint16_t bytes = (uint16_t)(1 + (r->bits + 7) / 8);
                if (bytes > d->cols[top].len[kind])
                    d->cols[top].len[kind] = bytes;
            }
            bool constant = v & 1, variable = v & 2;
            if (!mine || constant || !g.count || !g.size || g.size > 32 || !nu)
                goto clear;
            int open = depth > 16 ? 16 : depth; /* deeper collections than that share the 16th's node */
            uint16_t link = open > 0 && col >= 0 ? node_stack[open - 1] : 0;
            if (!variable) { /* an array: each element is the index of a usage that is on */
                int base = 0;
                for (int k = 0; k < nu; k++) {
                    struct hidp_field *f = hidp_add(d);
                    if (!f)
                        return false;
                    f->kind = kind, f->report_id = g.id, f->col = (uint8_t)top, f->bit_size = (uint8_t)g.size;
                    f->bit_pos = pos, f->count = (uint16_t)g.count, f->flags = (uint16_t)v, f->page = u[k].page;
                    f->umin = u[k].min, f->umax = u[k].max, f->abase = (uint16_t)base, f->link = link;
                    f->is_range = u[k].max != u[k].min, f->is_button = 1, f->is_array = 1;
                    f->lmin = g.lmin, f->lmax = g.lmax, f->pmin = g.pmin, f->pmax = g.pmax;
                    f->units = g.units, f->unit_exp = g.unit_exp, f->string = string, f->designator = designator;
                    f->index = d->indices[kind];
                    d->indices[kind] = (uint16_t)(d->indices[kind] + u[k].max - u[k].min + 1);
                    base += u[k].max - u[k].min + 1;
                }
                goto clear;
            }
            bool one = nu == 1 && u[0].min == u[0].max; /* a value array, or the same usage in each element */
            uint32_t e = 0;
            while (e < g.count) {
                uint16_t page, usage = hidp_nth(u, nu, (int)e, &page);
                uint32_t run = 1;
                if (one && g.size > 1) {
                    run = g.count; /* one usage over every element: a value array */
                } else { /* the elements of one Usage Minimum to Maximum, as Windows keeps them together */
                    uint16_t p2;
                    int entry = hidp_entry(u, nu, (int)e);
                    while (e + run < g.count && u[entry].max > u[entry].min &&
                           hidp_entry(u, nu, (int)(e + run)) == entry &&
                           hidp_nth(u, nu, (int)(e + run), &p2) == usage + run && p2 == page)
                        run++;
                }
                struct hidp_field *f = hidp_add(d);
                if (!f)
                    return false;
                f->kind = kind, f->report_id = g.id, f->col = (uint8_t)top, f->bit_size = (uint8_t)g.size;
                f->bit_pos = (uint16_t)(pos + e * g.size), f->count = (uint16_t)run, f->flags = (uint16_t)v;
                f->page = page, f->umin = usage, f->link = link;
                f->is_button = g.size == 1;
                f->is_range = run > 1 && !(one && g.size > 1);
                f->umax = f->is_range ? (uint16_t)(usage + run - 1) : usage;
                f->lmin = g.lmin, f->lmax = g.lmax, f->pmin = g.pmin, f->pmax = g.pmax;
                f->units = g.units, f->unit_exp = g.unit_exp, f->string = string, f->designator = designator;
                f->index = d->indices[kind];
                d->indices[kind] = (uint16_t)(d->indices[kind] + (f->is_range ? run : 1));
                e += run;
            }
            goto clear;
        }
        case 0xa0: { /* Collection */
            uint16_t page, usage = nu ? hidp_nth(u, nu, 0, &page) : 0;
            if (!nu && (have_min || have_max))
                usage = (uint16_t)umin, page = (uint16_t)(umin >> 16 ? umin >> 16 : g.page);
            else if (!nu)
                page = g.page;
            if (depth == 0) {
                if (d->ncols >= HIDP_MAX_COLS)
                    return false;
                top = d->ncols++;
                d->cols[top].usage = usage, d->cols[top].page = page;
                mine = col < 0 || top == col;
            }
            if (mine && col >= 0 && d->nnodes < HIDP_MAX_NODES && depth < 16) {
                int k = d->nnodes++;
                struct hidp_node *nd = &d->nodes[k];
                memset(nd, 0, sizeof(*nd));
                nd->usage = usage, nd->page = page, nd->type = (uint8_t)v;
                if (depth > 0) { /* the newest child first, as Windows lists them */
                    struct hidp_node *parent = &d->nodes[node_stack[depth - 1]];
                    nd->parent = node_stack[depth - 1];
                    nd->next = parent->children ? parent->first : 0;
                    parent->first = (uint16_t)k;
                    parent->children++;
                }
                node_stack[depth] = (uint16_t)k;
            } else if (depth < 16) {
                node_stack[depth] = depth ? node_stack[depth - 1] : 0;
            }
            depth++;
            goto clear;
        }
        case 0xc0: /* End Collection */
            if (depth > 0)
                depth--;
            goto clear;
        /* global items */
        case 0x04: g.page = (uint16_t)v; break;
        case 0x14: g.lmin = sv; break;
        case 0x24: g.lmax = n < 4 && g.lmin >= 0 && sv < 0 ? (int32_t)v : sv; break;
        case 0x34: g.pmin = sv; break;
        case 0x44: g.pmax = n < 4 && g.pmin >= 0 && sv < 0 ? (int32_t)v : sv; break;
        case 0x54: g.unit_exp = v; break;
        case 0x64: g.units = v; break;
        case 0x74: g.size = v; break;
        case 0x84: g.id = (uint8_t)v, d->ids = true; break;
        case 0x94: g.count = v; break;
        case 0xa4: if (sp < 4) stack[sp++] = g; break;
        case 0xb4: if (sp > 0) g = stack[--sp]; break;
        /* local items */
        case 0x08:
            if (nu < HIDP_MAX_USAGES)
                u[nu++] = (struct hidp_usage){(uint16_t)(n == 4 ? v >> 16 : g.page), (uint16_t)v, (uint16_t)v};
            break;
        case 0x18: umin = n == 4 ? v : (uint32_t)g.page << 16 | (v & 0xffff), have_min = true; break;
        case 0x28: umax = v & 0xffff, have_max = true; break;
        case 0x38: designator = (uint8_t)v; break;
        case 0x78: string = (uint8_t)v; break;
        default: break;
        }
        continue;
    clear: /* a main item ends the local items */
        nu = 0, have_min = have_max = false, umin = umax = 0, string = designator = 0;
    }
    if (col >= 0 && col >= d->ncols)
        return false;
    return d->ncols > 0;
}

#endif
