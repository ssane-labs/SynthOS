/* More of what vendor drivers import from ntoskrnl: bitmaps, generic and AVL tables, string helpers and
   wildcard matching, rundown protection and guarded mutexes, cancel-safe IRP queues, events by handle, object lookup by name, thread
   queries, symbolic links, physical memory copies, and the data exports a few drivers read. Before this, each of
   these resolved to a stub that only logged its name and returned STATUS_NOT_IMPLEMENTED, which for a call
   returning nothing left the driver using a structure nobody had set up. */

#define STATUS_NO_MORE_ITEMS ((NTSTATUS)0x8000001au)
#define STATUS_OBJECT_TYPE_MISMATCH ((NTSTATUS)0xc0000024u)
#define STATUS_UNSUPPORTED_COMPRESSION ((NTSTATUS)0xc000025fu)
#define STATUS_INVALID_CID ((NTSTATUS)0xc000000bu)

/* ---- bitmaps: RTL_BITMAP {ULONG SizeOfBitMap; PULONG Buffer} */

struct rtl_bitmap {
    uint32_t size, pad;
    uint32_t *buf;
};

static bool bit_get(const struct rtl_bitmap *b, uint32_t i)
{
    return (b->buf[i / 32] >> (i % 32)) & 1;
}

static void bit_put(struct rtl_bitmap *b, uint32_t i, bool v)
{
    if (v)
        b->buf[i / 32] |= 1u << (i % 32);
    else
        b->buf[i / 32] &= ~(1u << (i % 32));
}

static MS void RtlInitializeBitMap(struct rtl_bitmap *b, uint32_t *buf, uint32_t size)
{
    b->size = size, b->buf = buf;
}

static MS void RtlClearAllBits(struct rtl_bitmap *b)
{
    memset(b->buf, 0, ((b->size + 31) / 32) * 4);
}

static MS void RtlSetAllBits(struct rtl_bitmap *b)
{
    memset(b->buf, 0xff, ((b->size + 31) / 32) * 4);
}

static MS void RtlSetBits(struct rtl_bitmap *b, uint32_t start, uint32_t n)
{
    for (uint32_t i = start; i < start + n && i < b->size; i++)
        bit_put(b, i, true);
}

static MS void RtlClearBits(struct rtl_bitmap *b, uint32_t start, uint32_t n)
{
    for (uint32_t i = start; i < start + n && i < b->size; i++)
        bit_put(b, i, false);
}

static MS void RtlSetBit(struct rtl_bitmap *b, uint32_t i)
{
    if (i < b->size)
        bit_put(b, i, true);
}

static MS void RtlClearBit(struct rtl_bitmap *b, uint32_t i)
{
    if (i < b->size)
        bit_put(b, i, false);
}

static MS uint8_t RtlTestBit(const struct rtl_bitmap *b, uint32_t i)
{
    return i < b->size && bit_get(b, i);
}

static bool bits_all(const struct rtl_bitmap *b, uint32_t start, uint32_t n, bool v)
{
    if (start + n < start || start + n > b->size)
        return false;
    for (uint32_t i = start; i < start + n; i++)
        if (bit_get(b, i) != v)
            return false;
    return true;
}

static MS uint8_t RtlAreBitsClear(const struct rtl_bitmap *b, uint32_t start, uint32_t n)
{
    return bits_all(b, start, n, false);
}

static MS uint8_t RtlAreBitsSet(const struct rtl_bitmap *b, uint32_t start, uint32_t n)
{
    return bits_all(b, start, n, true);
}

static MS uint32_t RtlNumberOfSetBits(const struct rtl_bitmap *b)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < b->size; i++)
        n += bit_get(b, i);
    return n;
}

static MS uint32_t RtlNumberOfClearBits(const struct rtl_bitmap *b)
{
    return b->size - RtlNumberOfSetBits(b);
}

/* the first run of n bits of value v at or after hint, wrapping round once; 0xffffffff when there is none */
static uint32_t bits_find(const struct rtl_bitmap *b, uint32_t n, uint32_t hint, bool v)
{
    if (!n || n > b->size)
        return n ? ~0u : 0;
    if (hint >= b->size)
        hint = 0;
    for (uint32_t k = 0; k < b->size; k++) {
        uint32_t start = (hint + k) % b->size;
        if (start + n <= b->size && bits_all(b, start, n, v))
            return start;
    }
    return ~0u;
}

static MS uint32_t RtlFindClearBits(const struct rtl_bitmap *b, uint32_t n, uint32_t hint)
{
    return bits_find(b, n, hint, false);
}

static MS uint32_t RtlFindSetBits(const struct rtl_bitmap *b, uint32_t n, uint32_t hint)
{
    return bits_find(b, n, hint, true);
}

static MS uint32_t RtlFindClearBitsAndSet(struct rtl_bitmap *b, uint32_t n, uint32_t hint)
{
    uint32_t at = bits_find(b, n, hint, false);
    if (at != ~0u)
        RtlSetBits(b, at, n);
    return at;
}

static MS uint32_t RtlFindSetBitsAndClear(struct rtl_bitmap *b, uint32_t n, uint32_t hint)
{
    uint32_t at = bits_find(b, n, hint, true);
    if (at != ~0u)
        RtlClearBits(b, at, n);
    return at;
}

/* ---- generic tables: RTL_GENERIC_TABLE and RTL_AVL_TABLE share one balanced tree here. Each element is one
   allocation from the driver's AllocateRoutine: a 32-byte node (parent, left, right, height), then the data. */

struct gt_node {
    struct gt_node *parent, *left, *right;
    int64_t height;
};

struct gt_layout {
    uint32_t root, count, compare, allocate, free, restart;
};
/* RTL_AVL_TABLE: BalancedRoot (its RightChild is the tree), ..., NumberGenericTableElements at 0x2c,
   RestartKey 0x38, CompareRoutine 0x48, AllocateRoutine 0x50, FreeRoutine 0x58, TableContext 0x60 */
static const struct gt_layout gt_avl = {0x10, 0x2c, 0x48, 0x50, 0x58, 0x38};
/* RTL_GENERIC_TABLE: TableRoot 0, OrderedPointer 0x18 (the enumeration's place here), count 0x24, routines
   0x28, 0x30, 0x38, TableContext 0x40 */
static const struct gt_layout gt_plain = {0x00, 0x24, 0x28, 0x30, 0x38, 0x18};

typedef uint32_t(MS *gt_compare_fn)(void *table, const void *a, const void *b); /* 0 less, 1 greater, 2 equal */
typedef void *(MS *gt_alloc_fn)(void *table, uint32_t size);
typedef void(MS *gt_free_fn)(void *table, void *p);

#define GT_FIELD(t, off, type) (*(type *)((uint8_t *)(t) + (off)))
#define GT_DATA(n) ((void *)((n) + 1))

static int64_t gt_h(const struct gt_node *n)
{
    return n ? n->height : 0;
}

static void gt_fix(struct gt_node *n)
{
    n->height = 1 + MAX(gt_h(n->left), gt_h(n->right));
    if (n->left)
        n->left->parent = n;
    if (n->right)
        n->right->parent = n;
}

static struct gt_node *gt_rotate_right(struct gt_node *n)
{
    struct gt_node *l = n->left;
    n->left = l->right;
    l->right = n;
    gt_fix(n);
    gt_fix(l);
    return l;
}

static struct gt_node *gt_rotate_left(struct gt_node *n)
{
    struct gt_node *r = n->right;
    n->right = r->left;
    r->left = n;
    gt_fix(n);
    gt_fix(r);
    return r;
}

static struct gt_node *gt_balance(struct gt_node *n)
{
    gt_fix(n);
    int64_t d = gt_h(n->left) - gt_h(n->right);
    if (d > 1) {
        if (gt_h(n->left->left) < gt_h(n->left->right))
            n->left = gt_rotate_left(n->left);
        n = gt_rotate_right(n);
    } else if (d < -1) {
        if (gt_h(n->right->right) < gt_h(n->right->left))
            n->right = gt_rotate_right(n->right);
        n = gt_rotate_left(n);
    }
    return n;
}

static struct gt_node *gt_insert(void *t, const struct gt_layout *l, struct gt_node *n, struct gt_node *add,
                                 struct gt_node **found)
{
    if (!n)
        return add;
    uint32_t c = GT_FIELD(t, l->compare, gt_compare_fn)(t, GT_DATA(add), GT_DATA(n));
    if (c == 2) {
        *found = n;
        return n;
    }
    if (c == 0)
        n->left = gt_insert(t, l, n->left, add, found);
    else
        n->right = gt_insert(t, l, n->right, add, found);
    return *found ? n : gt_balance(n);
}

static struct gt_node *gt_take_min(struct gt_node *n, struct gt_node **min)
{
    if (!n->left) {
        *min = n;
        return n->right;
    }
    n->left = gt_take_min(n->left, min);
    return gt_balance(n);
}

static struct gt_node *gt_remove(void *t, const struct gt_layout *l, struct gt_node *n, const void *key,
                                 struct gt_node **gone)
{
    if (!n)
        return NULL;
    uint32_t c = GT_FIELD(t, l->compare, gt_compare_fn)(t, key, GT_DATA(n));
    if (c == 0)
        n->left = gt_remove(t, l, n->left, key, gone);
    else if (c == 1)
        n->right = gt_remove(t, l, n->right, key, gone);
    else {
        *gone = n;
        if (!n->left || !n->right)
            return n->left ? n->left : n->right;
        struct gt_node *min;
        struct gt_node *right = gt_take_min(n->right, &min);
        min->left = n->left;
        min->right = right;
        return gt_balance(min);
    }
    return gt_balance(n);
}

static struct gt_node *gt_root(void *t, const struct gt_layout *l)
{
    return GT_FIELD(t, l->root, struct gt_node *);
}

static void gt_set_root(void *t, const struct gt_layout *l, struct gt_node *r)
{
    if (r)
        r->parent = NULL;
    GT_FIELD(t, l->root, struct gt_node *) = r;
}

static struct gt_node *gt_first(struct gt_node *n)
{
    while (n && n->left)
        n = n->left;
    return n;
}

static struct gt_node *gt_next(struct gt_node *n)
{
    if (n->right)
        return gt_first(n->right);
    while (n->parent && n->parent->right == n)
        n = n->parent;
    return n->parent;
}

static void gt_init(void *t, const struct gt_layout *l, size_t size, void *compare, void *alloc, void *free_fn,
                    void *context)
{
    memset(t, 0, size);
    GT_FIELD(t, l->compare, void *) = compare;
    GT_FIELD(t, l->allocate, void *) = alloc;
    GT_FIELD(t, l->free, void *) = free_fn;
    GT_FIELD(t, size - 8, void *) = context;
    if (l == &gt_plain) { /* InsertOrderList: an empty list */
        GT_FIELD(t, 8, void *) = (uint8_t *)t + 8;
        GT_FIELD(t, 16, void *) = (uint8_t *)t + 8;
    }
}

static void *gt_insert_element(void *t, const struct gt_layout *l, const void *buf, uint32_t size, uint8_t *fresh)
{
    struct gt_node *add = GT_FIELD(t, l->allocate, gt_alloc_fn)(t, (uint32_t)sizeof(struct gt_node) + size);
    if (fresh)
        *fresh = 0;
    if (!add)
        return NULL;
    memset(add, 0, sizeof(*add));
    add->height = 1;
    memcpy(GT_DATA(add), buf, size);
    struct gt_node *found = NULL;
    struct gt_node *root = gt_insert(t, l, gt_root(t, l), add, &found);
    if (found) {
        GT_FIELD(t, l->free, gt_free_fn)(t, add);
        return GT_DATA(found);
    }
    gt_set_root(t, l, root);
    GT_FIELD(t, l->count, uint32_t)++;
    if (fresh)
        *fresh = 1;
    return GT_DATA(add);
}

static void *gt_lookup(void *t, const struct gt_layout *l, const void *key)
{
    for (struct gt_node *n = gt_root(t, l); n;) {
        uint32_t c = GT_FIELD(t, l->compare, gt_compare_fn)(t, key, GT_DATA(n));
        if (c == 2)
            return GT_DATA(n);
        n = c == 0 ? n->left : n->right;
    }
    return NULL;
}

static uint8_t gt_delete(void *t, const struct gt_layout *l, const void *key)
{
    struct gt_node *gone = NULL;
    struct gt_node *root = gt_remove(t, l, gt_root(t, l), key, &gone);
    if (!gone)
        return 0;
    gt_set_root(t, l, root);
    GT_FIELD(t, l->count, uint32_t)--;
    GT_FIELD(t, l->restart, void *) = NULL;
    GT_FIELD(t, l->free, gt_free_fn)(t, gone);
    return 1;
}

/* EnumerateWithoutSplaying(table, &RestartKey): the place is the caller's; NULL starts over */
static void *gt_enumerate_key(void *t, const struct gt_layout *l, void **key)
{
    struct gt_node *n = *key ? gt_next((struct gt_node *)*key) : gt_first(gt_root(t, l));
    *key = n;
    return n ? GT_DATA(n) : NULL;
}

/* Enumerate(table, Restart): the same, with the place kept in the table */
static void *gt_enumerate(void *t, const struct gt_layout *l, uint8_t restart)
{
    void **at = &GT_FIELD(t, l->restart, void *);
    if (restart)
        *at = NULL;
    return gt_enumerate_key(t, l, at);
}

static void *gt_element(void *t, const struct gt_layout *l, uint32_t index)
{
    struct gt_node *n = gt_first(gt_root(t, l));
    for (uint32_t i = 0; n && i < index; i++)
        n = gt_next(n);
    return n ? GT_DATA(n) : NULL;
}

static MS void RtlInitializeGenericTableAvl(void *t, void *cmp, void *alloc, void *free_fn, void *ctx)
{
    gt_init(t, &gt_avl, 0x68, cmp, alloc, free_fn, ctx);
}

static MS void *RtlInsertElementGenericTableAvl(void *t, const void *buf, uint32_t size, uint8_t *fresh)
{
    return gt_insert_element(t, &gt_avl, buf, size, fresh);
}

static MS void *RtlInsertElementGenericTableFullAvl(void *t, const void *buf, uint32_t size, uint8_t *fresh,
                                                    void *node, uint32_t where)
{
    (void)node, (void)where;
    return gt_insert_element(t, &gt_avl, buf, size, fresh);
}

static MS void *RtlLookupElementGenericTableAvl(void *t, const void *key)
{
    return gt_lookup(t, &gt_avl, key);
}

static MS uint8_t RtlDeleteElementGenericTableAvl(void *t, const void *key)
{
    return gt_delete(t, &gt_avl, key);
}

static MS void *RtlEnumerateGenericTableAvl(void *t, uint8_t restart)
{
    return gt_enumerate(t, &gt_avl, restart);
}

static MS void *RtlEnumerateGenericTableWithoutSplayingAvl(void *t, void **key)
{
    return gt_enumerate_key(t, &gt_avl, key);
}

static MS void *RtlGetElementGenericTableAvl(void *t, uint32_t i)
{
    return gt_element(t, &gt_avl, i);
}

static MS uint32_t RtlNumberGenericTableElementsAvl(void *t)
{
    return GT_FIELD(t, gt_avl.count, uint32_t);
}

static MS uint8_t RtlIsGenericTableEmptyAvl(void *t)
{
    return !gt_root(t, &gt_avl);
}

static MS void RtlInitializeGenericTable(void *t, void *cmp, void *alloc, void *free_fn, void *ctx)
{
    gt_init(t, &gt_plain, 0x48, cmp, alloc, free_fn, ctx);
}

static MS void *RtlInsertElementGenericTable(void *t, const void *buf, uint32_t size, uint8_t *fresh)
{
    return gt_insert_element(t, &gt_plain, buf, size, fresh);
}

static MS void *RtlLookupElementGenericTable(void *t, const void *key)
{
    return gt_lookup(t, &gt_plain, key);
}

static MS uint8_t RtlDeleteElementGenericTable(void *t, const void *key)
{
    return gt_delete(t, &gt_plain, key);
}

static MS void *RtlEnumerateGenericTable(void *t, uint8_t restart)
{
    return gt_enumerate(t, &gt_plain, restart);
}

static MS void *RtlEnumerateGenericTableWithoutSplaying(void *t, void **key)
{
    return gt_enumerate_key(t, &gt_plain, key);
}

static MS void *RtlGetElementGenericTable(void *t, uint32_t i)
{
    return gt_element(t, &gt_plain, i);
}

static MS uint32_t RtlNumberGenericTableElements(void *t)
{
    return GT_FIELD(t, gt_plain.count, uint32_t);
}

static MS uint8_t RtlIsGenericTableEmpty(void *t)
{
    return !gt_root(t, &gt_plain);
}

/* ---- strings */

static MS uint16_t RtlUpcaseUnicodeChar(uint16_t c)
{
    return k_towupper(c);
}

static MS uint16_t RtlDowncaseUnicodeChar(uint16_t c)
{
    return (uint16_t)wlower(c);
}

static NTSTATUS ustr_alloc(struct ustr *u, uint16_t bytes)
{
    u->buf = kzalloc(bytes + 2u);
    if (!u->buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    u->max = (uint16_t)(bytes + 2u);
    return STATUS_SUCCESS;
}

static NTSTATUS ustr_case(struct ustr *dst, const struct ustr *src, uint8_t alloc, bool upper)
{
    if (alloc) {
        NTSTATUS s = ustr_alloc(dst, src->len);
        if (s)
            return s;
    } else if (dst->max < src->len) {
        return STATUS_BUFFER_OVERFLOW;
    }
    for (uint16_t i = 0; i < src->len / 2; i++)
        dst->buf[i] = upper ? k_towupper(src->buf[i]) : (uint16_t)wlower(src->buf[i]);
    dst->len = src->len;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlUpcaseUnicodeString(struct ustr *dst, const struct ustr *src, uint8_t alloc)
{
    return ustr_case(dst, src, alloc, true);
}

static MS NTSTATUS RtlDowncaseUnicodeString(struct ustr *dst, const struct ustr *src, uint8_t alloc)
{
    return ustr_case(dst, src, alloc, false);
}

static MS uint8_t RtlPrefixUnicodeString(const struct ustr *prefix, const struct ustr *s, uint8_t nocase)
{
    if (prefix->len > s->len)
        return 0;
    for (uint16_t i = 0; i < prefix->len / 2; i++) {
        uint16_t a = prefix->buf[i], b = s->buf[i];
        if (nocase ? k_towupper(a) != k_towupper(b) : a != b)
            return 0;
    }
    return 1;
}

static MS uint8_t RtlCreateUnicodeString(struct ustr *u, const uint16_t *s)
{
    size_t n = k_wcslen(s) * 2;
    if (n > 0xfffc || ustr_alloc(u, (uint16_t)n))
        return 0;
    memcpy(u->buf, s, n);
    u->len = (uint16_t)n;
    return 1;
}

static MS NTSTATUS RtlDuplicateUnicodeString(uint32_t flags, const struct ustr *src, struct ustr *dst)
{
    if (!src || !src->len) {
        memset(dst, 0, sizeof(*dst));
        return (flags & 2) ? STATUS_SUCCESS : ustr_alloc(dst, 0);
    }
    NTSTATUS s = ustr_alloc(dst, src->len);
    if (s)
        return s;
    memcpy(dst->buf, src->buf, src->len);
    dst->len = src->len;
    return STATUS_SUCCESS;
}

static MS void RtlCopyString(struct astr *dst, const struct astr *src)
{
    if (!src) {
        dst->len = 0;
        return;
    }
    uint16_t n = MIN(src->len, dst->max);
    memcpy(dst->buf, src->buf, n);
    dst->len = n;
    if (n < dst->max)
        dst->buf[n] = 0;
}

/* HASH_STRING_ALGORITHM_X65599, the default */
static MS NTSTATUS RtlHashUnicodeString(const struct ustr *s, uint8_t nocase, uint32_t algorithm, uint32_t *out)
{
    if (!s || !out || algorithm > 1)
        return STATUS_INVALID_PARAMETER;
    uint32_t h = 0;
    for (uint16_t i = 0; i < s->len / 2; i++)
        h = h * 65599u + (nocase ? k_towupper(s->buf[i]) : s->buf[i]);
    *out = h;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlUnicodeToMultiByteN(char *out, uint32_t cap, uint32_t *written, const uint16_t *in,
                                          uint32_t bytes)
{
    uint32_t n = MIN(cap, bytes / 2);
    for (uint32_t i = 0; i < n; i++)
        out[i] = in[i] < 128 ? (char)in[i] : '?';
    if (written)
        *written = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlMultiByteToUnicodeN(uint16_t *out, uint32_t cap, uint32_t *written, const char *in,
                                          uint32_t bytes)
{
    uint32_t n = MIN(cap / 2, bytes);
    for (uint32_t i = 0; i < n; i++)
        out[i] = (uint8_t)in[i];
    if (written)
        *written = n * 2;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlUnicodeToMultiByteSize(uint32_t *size, const uint16_t *in, uint32_t bytes)
{
    (void)in;
    *size = bytes / 2;
    return STATUS_SUCCESS;
}

/* FsRtlIsNameInExpression: * and ? as in a file name, plus DOS_STAR (<), DOS_QM (>) and DOS_DOT (") which the
   upper-case expressions FindFirstFile builds use */
static bool name_match(const uint16_t *e, size_t en, const uint16_t *n, size_t nn, bool nocase, int depth)
{
    if (depth > 64)
        return false;
    while (en) {
        uint16_t c = *e;
        if (c == '*' || c == '<') {
            /* DOS_STAR (<) stops before the name's last dot; * takes anything */
            size_t most = nn;
            if (c == '<')
                for (size_t j = 0; j < nn; j++)
                    if (n[j] == '.')
                        most = j;
            e++, en--;
            for (size_t k = 0; k <= most; k++)
                if (name_match(e, en, n + k, nn - k, nocase, depth + 1))
                    return true;
            return false;
        }
        if (c == '>') { /* DOS_QM: one character, or nothing at a dot or the end */
            e++, en--;
            if (nn && n[0] != '.') {
                if (name_match(e, en, n + 1, nn - 1, nocase, depth + 1))
                    return true;
            }
            continue;
        }
        if (c == '"') { /* DOS_DOT: a dot, or nothing at the end */
            e++, en--;
            if (nn && n[0] == '.') {
                n++, nn--;
            } else if (nn) {
                return false;
            }
            continue;
        }
        if (!nn)
            return false;
        if (c != '?') {
            uint16_t a = c, b = n[0];
            if (nocase)
                a = k_towupper(a), b = k_towupper(b);
            if (a != b)
                return false;
        }
        e++, en--, n++, nn--;
    }
    return nn == 0;
}

static MS uint8_t FsRtlIsNameInExpression(const struct ustr *expr, const struct ustr *name, uint8_t nocase,
                                          const uint16_t *upcase)
{
    (void)upcase;
    return name_match(expr->buf, expr->len / 2, name->buf, name->len / 2, nocase, 0);
}

static MS uint8_t FsRtlDoesNameContainWildCards(const struct ustr *name)
{
    for (uint16_t i = 0; i < name->len / 2; i++)
        if (name->buf[i] == '*' || name->buf[i] == '?' || name->buf[i] == '<' || name->buf[i] == '>' ||
            name->buf[i] == '"')
            return 1;
    return 0;
}

static MS uint16_t *k_wcsncpy(uint16_t *d, const uint16_t *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; i++)
        d[i] = s[i];
    for (; i < n; i++)
        d[i] = 0;
    return d;
}

static MS int k_strcpy_s(char *d, size_t cap, const char *s)
{
    size_t n = strlen(s);
    if (!d || n >= cap) {
        if (d && cap)
            d[0] = 0;
        return 34; /* ERANGE */
    }
    memcpy(d, s, n + 1);
    return 0;
}

static MS int k_wcscat_s(uint16_t *d, size_t cap, const uint16_t *s)
{
    size_t have = k_wcslen(d), n = k_wcslen(s);
    if (have + n >= cap)
        return 34;
    memcpy(d + have, s, (n + 1) * 2);
    return 0;
}

static MS int k_strcat_s(char *d, size_t cap, const char *s)
{
    size_t have = strlen(d), n = strlen(s);
    if (have + n >= cap)
        return 34;
    memcpy(d + have, s, n + 1);
    return 0;
}

/* ---- rundown protection: EX_RUNDOWN_REF is a count of 2 per holder, bit 0 set once it is run down */

static MS void ExInitializeRundownProtection(uint64_t *r)
{
    *r = 0;
}

static MS uint8_t ExAcquireRundownProtection(uint64_t *r)
{
    if (*r & 1)
        return 0;
    *r += 2;
    return 1;
}

static MS uint8_t ExAcquireRundownProtectionEx(uint64_t *r, uint32_t n)
{
    if (*r & 1)
        return 0;
    *r += 2ull * n;
    return 1;
}

static MS void ExReleaseRundownProtection(uint64_t *r)
{
    if (*r >= 2)
        *r -= 2;
}

static MS void ExReleaseRundownProtectionEx(uint64_t *r, uint32_t n)
{
    *r = *r >= 2ull * n ? *r - 2ull * n : (*r & 1);
}

/* the holders run on this processor in turns, so they are let run until they let go */
static MS void ExWaitForRundownProtectionRelease(uint64_t *r)
{
    for (int i = 0; i < 1000 && *r >= 2; i++)
        ZwYieldExecution();
    *r = 1;
}

static MS void ExReInitializeRundownProtection(uint64_t *r)
{
    *r = 0;
}

static MS void ExRundownCompleted(uint64_t *r)
{
    *r = 1;
}

/* ---- guarded mutexes: like the fast mutexes, nothing to wait for with one driver thread running at a time */

static MS void KeInitializeGuardedMutex(uint8_t *m)
{
    memset(m, 0, 0x38);
    *(int32_t *)m = 1; /* Count */
}

/* ---- events by handle: ZwCreateEvent, ZwSetEvent, waits on them */

static MS NTSTATUS ZwCreateEvent(void **h, uint32_t access, const struct obj_attr *oa, int type, uint8_t state)
{
    (void)access, (void)oa;
    struct dispatcher_header *e = kzalloc(24);
    if (!e)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(e, type, state);
    NTSTATUS s = ObOpenObjectByPointer(e, 0, NULL, 0, NULL, 0, h);
    if (s)
        kfree(e);
    return s;
}

static MS NTSTATUS ZwSetEvent(void *h, int32_t *previous)
{
    struct dispatcher_header *e = object_of_handle(h);
    if (!e || e->type > 1)
        return STATUS_INVALID_HANDLE;
    int32_t was = KeSetEvent(e, 0, 0);
    if (previous)
        *previous = was;
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwClearEvent(void *h)
{
    struct dispatcher_header *e = object_of_handle(h);
    if (!e || e->type > 1)
        return STATUS_INVALID_HANDLE;
    e->signal = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwResetEvent(void *h, int32_t *previous)
{
    struct dispatcher_header *e = object_of_handle(h);
    if (!e || e->type > 1)
        return STATUS_INVALID_HANDLE;
    if (previous)
        *previous = e->signal;
    e->signal = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS zw_wait(void *h, uint8_t alertable, const int64_t *timeout)
{
    if (thread_of_handle(h))
        return ZwWaitForSingleObject(h, alertable, timeout);
    void *o = object_of_handle(h);
    if (!o)
        return STATUS_INVALID_HANDLE;
    return KeWaitForSingleObject(o, 0, 0, alertable, timeout);
}

/* IoCreateNotificationEvent / IoCreateSynchronizationEvent: named events; the name is not shared here */
static MS void *IoCreateNotificationEvent(const struct ustr *name, void **h)
{
    (void)name;
    return ZwCreateEvent(h, 0, NULL, 0, 1) ? NULL : object_of_handle(*h);
}

static MS void *IoCreateSynchronizationEvent(const struct ustr *name, void **h)
{
    (void)name;
    return ZwCreateEvent(h, 0, NULL, 1, 1) ? NULL : object_of_handle(*h);
}

/* ---- objects by name */

static MS NTSTATUS ObReferenceObjectByName(const struct ustr *name, uint32_t attrs, void *access_state,
                                           uint32_t access, void *type, int8_t mode, void *parse, void **out)
{
    (void)attrs, (void)access_state, (void)access, (void)type, (void)mode, (void)parse;
    char n[96];
    narrow(name, n, sizeof(n));
    if (!str_ncasecmp(n, "\\Driver\\", 8) || !str_ncasecmp(n, "\\FileSystem\\", 12)) {
        const char *want = strchr(n + 1, '\\') + 1;
        for (int i = 0; i < MAX_DRIVERS; i++)
            if (drivers[i].used && drivers[i].obj && !str_casecmp(drivers[i].name, want)) {
                *out = drivers[i].obj;
                return STATUS_SUCCESS;
            }
    }
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].obj && !str_casecmp(devices[i].name, n)) {
            *out = devices[i].obj;
            return STATUS_SUCCESS;
        }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

static MS NTSTATUS ObQueryNameString(void *obj, uint8_t *info, uint32_t cap, uint32_t *ret)
{
    char n[96] = "";
    for (int i = 0; i < MAX_DRIVERS && !n[0]; i++)
        if (drivers[i].used && drivers[i].obj == obj)
            ksnprintf(n, sizeof(n), "\\Driver\\%s", drivers[i].name);
    for (int i = 0; i < MAX_DEVICES && !n[0]; i++)
        if (devices[i].obj && (void *)devices[i].obj == obj)
            str_copy(n, devices[i].name, sizeof(n));
    size_t len = strlen(n);
    uint32_t need = (uint32_t)(sizeof(struct ustr) + (len + 1) * 2);
    if (ret)
        *ret = need;
    if (cap < need)
        return STATUS_INFO_LENGTH_MISMATCH;
    struct ustr *u = (struct ustr *)info;
    u->buf = (uint16_t *)(info + sizeof(struct ustr));
    for (size_t i = 0; i <= len; i++)
        u->buf[i] = (uint8_t)n[i];
    u->len = (uint16_t)(len * 2);
    u->max = (uint16_t)(len * 2 + 2);
    return STATUS_SUCCESS;
}

static MS NTSTATUS IoEnumerateDeviceObjectList(struct drv_obj *drv, struct dev_obj **list, uint32_t cap,
                                               uint32_t *count)
{
    uint32_t n = 0;
    for (struct dev_obj *d = drv ? drv->device : NULL; d; d = d->next) {
        if (n < cap / sizeof(*list)) {
            ObfReferenceObject(d);
            list[n] = d;
        }
        n++;
    }
    *count = n;
    return n * sizeof(*list) > cap ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}

static MS void *IoGetRelatedDeviceObject(struct file_obj *f)
{
    for (int i = 0; i < MAX_OPEN; i++)
        if (opened[i].used && opened[i].file == f)
            return opened[i].dev;
    return NULL;
}

static MS uint8_t ObReferenceObjectSafe(void *o)
{
    return o != NULL;
}

static MS NTSTATUS ObCloseHandle(void *h, int8_t mode)
{
    (void)mode;
    return ZwClose(h);
}

/* ---- symbolic links: \??\C: and the other drive letters name one volume device here */

#define LINK_HANDLE_BASE 0x79000000u
static char link_targets[8][96];

static MS NTSTATUS ZwOpenSymbolicLinkObject(void **h, uint32_t access, const struct obj_attr *oa)
{
    (void)access;
    char n[192];
    narrow(oa ? oa->name : NULL, n, sizeof(n));
    const char *rest = n;
    if (!str_ncasecmp(rest, "\\??\\", 4))
        rest += 4;
    else if (!str_ncasecmp(rest, "\\DosDevices\\", 12))
        rest += 12;
    else if (!str_ncasecmp(rest, "\\GLOBAL??\\", 10))
        rest += 10;
    char target[96] = "";
    if (((rest[0] | 32) >= 'a' && (rest[0] | 32) <= 'z') && rest[1] == ':' && !rest[2])
        str_copy(target, "\\Device\\HarddiskVolume1", sizeof(target));
    if (!str_casecmp(n, "\\SystemRoot"))
        str_copy(target, "\\Device\\HarddiskVolume1\\Windows", sizeof(target));
    for (int i = 0; i < MAX_LINKS && !target[0]; i++)
        if (links[i].name[0] && !str_casecmp(links[i].name, rest))
            str_copy(target, links[i].target, sizeof(target));
    if (!target[0])
        return STATUS_OBJECT_NAME_NOT_FOUND;
    for (int i = 0; i < 8; i++)
        if (!link_targets[i][0]) {
            str_copy(link_targets[i], target, sizeof(link_targets[i]));
            *h = (void *)(uintptr_t)(LINK_HANDLE_BASE + i * 4u);
            return STATUS_SUCCESS;
        }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static char *link_of_handle(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (v < LINK_HANDLE_BASE || v >= LINK_HANDLE_BASE + 8 * 4u || (v & 3))
        return NULL;
    char *t = link_targets[(v - LINK_HANDLE_BASE) / 4];
    return t[0] ? t : NULL;
}

static bool close_link_handle(void *h)
{
    char *t = link_of_handle(h);
    if (!t)
        return false;
    t[0] = 0;
    return true;
}

static MS NTSTATUS ZwQuerySymbolicLinkObject(void *h, struct ustr *out, uint32_t *ret)
{
    const char *t = link_of_handle(h);
    if (!t)
        return STATUS_INVALID_HANDLE;
    size_t n = strlen(t);
    if (ret)
        *ret = (uint32_t)(n * 2);
    if (out->max < n * 2)
        return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < n; i++)
        out->buf[i] = (uint8_t)t[i];
    out->len = (uint16_t)(n * 2);
    return STATUS_SUCCESS;
}

/* IoVolumeDeviceToDosName: the one volume is C: */
static MS NTSTATUS IoVolumeDeviceToDosName(void *dev, struct ustr *out)
{
    (void)dev;
    if (ustr_alloc(out, 4))
        return STATUS_INSUFFICIENT_RESOURCES;
    out->buf[0] = 'C', out->buf[1] = ':';
    out->len = 4;
    return STATUS_SUCCESS;
}

/* ---- threads and processes */

static MS void *PsGetThreadProcess(void *thread)
{
    return thread_of_object(thread) ? system_process : IoGetCurrentProcess();
}

static MS uint64_t PsGetThreadProcessId(void *thread)
{
    return thread_of_object(thread) ? 4 : caller_pid;
}

static MS void *IoThreadToProcess(void *thread)
{
    return PsGetThreadProcess(thread);
}

static MS uint32_t IoGetRequestorProcessId(void *irp)
{
    (void)irp;
    return caller_pid;
}

static MS uint8_t PsIsThreadTerminating(void *thread)
{
    (void)thread;
    return 0;
}

static MS uint32_t PsGetProcessSessionId(void *p)
{
    return p == system_process ? 0 : 1;
}

static MS uint32_t PsGetCurrentProcessSessionId(void)
{
    return running ? 0 : 1;
}

static MS NTSTATUS PsLookupThreadByThreadId(uint64_t tid, void **out)
{
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].obj && threads[i].id == tid) {
            *out = threads[i].obj;
            return STATUS_SUCCESS;
        }
    if (tid == caller_tid && !running) {
        *out = fake_thread;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_CID;
}

static MS uint8_t IoIsSystemThread(void *thread)
{
    return thread_of_object(thread) != NULL;
}

static MS uint64_t IoGetRemainingStackSize(void)
{
    return 0x2000;
}

static void *top_level_irp;

static MS void *IoGetTopLevelIrp(void)
{
    return top_level_irp;
}

static MS void IoSetTopLevelIrp(void *irp)
{
    top_level_irp = irp;
}

static MS uint8_t KeAreAllApcsDisabled(void)
{
    return 0;
}

/* APCs: the kernel routine runs at once, in the thread that queued it; the normal routine after it */
struct kapc {
    uint8_t type, spare, size, spare2;
    uint32_t spare3;
    void *thread;
    void *list[2];
    void *kernel, *rundown, *normal, *normal_context, *arg1, *arg2;
};

static MS void KeInitializeApc(struct kapc *a, void *thread, int env, void *kernel, void *rundown, void *normal,
                               int8_t mode, void *ctx)
{
    (void)env, (void)mode;
    memset(a, 0, sizeof(*a));
    a->type = 0x12, a->size = 0x58;
    a->thread = thread, a->kernel = kernel, a->rundown = rundown, a->normal = normal;
    a->normal_context = ctx;
}

static MS uint8_t KeInsertQueueApc(struct kapc *a, void *arg1, void *arg2, int32_t boost)
{
    (void)boost;
    void *normal = a->normal, *ctx = a->normal_context;
    a->arg1 = arg1, a->arg2 = arg2;
    if (a->kernel)
        ((void(MS *)(void *, void **, void **, void **, void **))a->kernel)(a, &normal, &ctx, &a->arg1, &a->arg2);
    if (normal)
        ((void(MS *)(void *, void *, void *))normal)(ctx, a->arg1, a->arg2);
    return 1;
}

/* ---- processors */

static MS uint16_t KeGetCurrentNodeNumber(void)
{
    return 0;
}

static MS void KeQueryNodeActiveAffinity(uint16_t node, uint64_t *affinity, uint16_t *count)
{
    (void)node;
    if (affinity) { /* GROUP_AFFINITY {Mask, Group, Reserved[3]} */
        affinity[0] = v_processors >= 64 ? ~0ull : (1ull << v_processors) - 1;
        affinity[1] = 0;
    }
    if (count)
        *count = v_processors;
}

/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, RelationProcessorCore (0) and RelationAll (0xffff): one core
   record per processor */
static MS NTSTATUS KeQueryLogicalProcessorRelationship(const void *number, int relation, uint8_t *out,
                                                       uint32_t *len)
{
    (void)number;
    if (relation != 0 && relation != 0xffff)
        return STATUS_NOT_SUPPORTED;
    uint32_t one = 0x30, need = one * v_processors;
    if (!len)
        return STATUS_INVALID_PARAMETER;
    if (*len < need || !out) {
        *len = need;
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    memset(out, 0, need);
    for (uint32_t i = 0; i < v_processors; i++) {
        uint8_t *r = out + i * one;
        *(uint32_t *)r = 0, *(uint32_t *)(r + 4) = one;
        r[8] = 0;                                /* Flags */
        *(uint16_t *)(r + 0x1e) = 1;             /* GroupCount */
        *(uint64_t *)(r + 0x20) = 1ull << i;     /* GroupMask[0].Mask */
    }
    *len = need;
    return STATUS_SUCCESS;
}

static MS NTSTATUS KeRegisterNmiCallback(void *fn, void *ctx)
{
    (void)fn, (void)ctx;
    return STATUS_SUCCESS; /* the handle: never called, no NMIs are passed on */
}

/* ---- memory */

static MS uint8_t MmIsNonPagedSystemAddressValid(void *va)
{
    return MmIsAddressValid(va);
}

/* MmCopyMemory: MM_COPY_MEMORY_PHYSICAL (1) from a physical address, MM_COPY_MEMORY_VIRTUAL (2) from an
   address that may not be mapped */
static MS NTSTATUS MmCopyMemory(void *to, uint64_t from, uint64_t n, uint32_t flags, uint64_t *done)
{
    *done = 0;
    if (flags == 2) {
        for (uint64_t i = 0; i < n; i += 4096 - ((from + i) & 4095)) {
            uint64_t chunk = MIN(n - i, 4096 - ((from + i) & 4095));
            if (!MmIsAddressValid((void *)(uintptr_t)(from + i)))
                return STATUS_ACCESS_VIOLATION;
            memcpy((uint8_t *)to + i, (const void *)(uintptr_t)(from + i), chunk);
            *done += chunk;
        }
        return STATUS_SUCCESS;
    }
    if (flags != 1)
        return STATUS_INVALID_PARAMETER;
    for (uint64_t i = 0; i < n;) {
        uint64_t at = from + i, chunk = MIN(n - i, 4096 - (at & 4095));
        void *m = MmMapIoSpace(at & ~4095ull, 4096, 0);
        if (!m)
            return STATUS_ACCESS_VIOLATION;
        memcpy((uint8_t *)to + i, (uint8_t *)m + (at & 4095), chunk);
        vmm_unmap((uintptr_t)m, 4096);
        i += chunk;
        *done = i;
    }
    return STATUS_SUCCESS;
}

static MS NTSTATUS MmProtectMdlSystemAddress(void *mdl, uint32_t protect)
{
    (void)mdl, (void)protect;
    return STATUS_SUCCESS;
}

/* RtlCaptureStackBackTrace: the caller's own return address; the frames above it are not walked */
static MS uint16_t RtlCaptureStackBackTrace(uint32_t skip, uint32_t count, void **out, uint32_t *hash)
{
    if (skip || !count) {
        if (hash)
            *hash = 0;
        return 0;
    }
    out[0] = __builtin_return_address(0);
    if (hash)
        *hash = (uint32_t)(uintptr_t)out[0];
    return 1;
}

/* ---- cancel-safe IRP queues (IoCsq*): the driver keeps the queue and its lock; these calls set and clear the
   cancel routine around it, the way Windows's csq.c does. IO_CSQ: Type, then the six routines. */

#define IO_TYPE_CSQ_IRP_CONTEXT 1
#define IO_TYPE_CSQ 2
#define IO_TYPE_CSQ_EX 3

struct io_csq {
    uint32_t type, pad;
    void *insert, *remove, *peek, *acquire, *release, *complete, *reserve;
};

struct csq_ctx { /* IO_CSQ_IRP_CONTEXT */
    uint32_t type, pad;
    struct irp *irp;
    struct io_csq *csq;
};

typedef void(MS *csq_insert_fn)(struct io_csq *, struct irp *);
typedef NTSTATUS(MS *csq_insert_ex_fn)(struct io_csq *, struct irp *, void *);
typedef void(MS *csq_irp_fn)(struct io_csq *, struct irp *);
typedef struct irp *(MS *csq_peek_fn)(struct io_csq *, struct irp *, void *);
typedef void(MS *csq_acquire_fn)(struct io_csq *, uint8_t *);
typedef void(MS *csq_release_fn)(struct io_csq *, uint8_t);

static struct io_csq *csq_of(struct irp *irp, struct csq_ctx **ctx)
{
    void *p = irp->driver_context[3];
    *ctx = NULL;
    if (p && *(uint32_t *)p == IO_TYPE_CSQ_IRP_CONTEXT) {
        *ctx = p;
        return (*ctx)->csq;
    }
    return p;
}

static void csq_unlink(struct irp *irp, struct csq_ctx *ctx)
{
    if (ctx)
        ctx->irp = NULL;
    irp->driver_context[3] = NULL;
}

static MS void csq_cancel(struct dev_obj *dev, struct irp *irp)
{
    (void)dev;
    struct csq_ctx *ctx;
    struct io_csq *csq = csq_of(irp, &ctx);
    if (!csq)
        return;
    uint8_t irql = 0;
    ((csq_acquire_fn)csq->acquire)(csq, &irql);
    ((csq_irp_fn)csq->remove)(csq, irp);
    csq_unlink(irp, ctx);
    ((csq_release_fn)csq->release)(csq, irql);
    ((csq_irp_fn)csq->complete)(csq, irp);
}

static MS NTSTATUS IoCsqInitialize(struct io_csq *csq, void *insert, void *remove, void *peek, void *acquire,
                                   void *release, void *complete)
{
    *csq = (struct io_csq){IO_TYPE_CSQ, 0, insert, remove, peek, acquire, release, complete, NULL};
    return STATUS_SUCCESS;
}

static MS NTSTATUS IoCsqInitializeEx(struct io_csq *csq, void *insert, void *remove, void *peek, void *acquire,
                                     void *release, void *complete)
{
    IoCsqInitialize(csq, insert, remove, peek, acquire, release, complete);
    csq->type = IO_TYPE_CSQ_EX;
    return STATUS_SUCCESS;
}

static MS NTSTATUS IoCsqInsertIrpEx(struct io_csq *csq, struct irp *irp, struct csq_ctx *ctx, void *insert_ctx)
{
    uint8_t irql = 0;
    if (ctx)
        *ctx = (struct csq_ctx){IO_TYPE_CSQ_IRP_CONTEXT, 0, irp, csq};
    irp->driver_context[3] = ctx ? (void *)ctx : (void *)csq;
    ((csq_acquire_fn)csq->acquire)(csq, &irql);
    if (csq->type == IO_TYPE_CSQ_EX) {
        NTSTATUS s = ((csq_insert_ex_fn)csq->insert)(csq, irp, insert_ctx);
        if (s) {
            csq_unlink(irp, ctx);
            ((csq_release_fn)csq->release)(csq, irql);
            return s;
        }
    } else {
        ((csq_insert_fn)csq->insert)(csq, irp);
    }
    irp->cancel_routine = (void *)csq_cancel;
    if (irp->current_location <= irp->stack_count)
        irp->current_stack->control |= SL_PENDING_RETURNED; /* IoMarkIrpPending */
    if (irp->cancel) { /* cancelled before the routine was set: it is not called, so take it back now */
        irp->cancel_routine = NULL;
        ((csq_irp_fn)csq->remove)(csq, irp);
        csq_unlink(irp, ctx);
        ((csq_release_fn)csq->release)(csq, irql);
        ((csq_irp_fn)csq->complete)(csq, irp);
        return STATUS_PENDING;
    }
    ((csq_release_fn)csq->release)(csq, irql);
    return STATUS_PENDING;
}

static MS void IoCsqInsertIrp(struct io_csq *csq, struct irp *irp, struct csq_ctx *ctx)
{
    IoCsqInsertIrpEx(csq, irp, ctx, NULL);
}

/* takes the IRP off the queue unless its cancel routine has already been taken, which means it is being
   cancelled and the cancel routine finishes it */
static bool csq_claim(struct io_csq *csq, struct irp *irp)
{
    if (!irp->cancel_routine)
        return false;
    irp->cancel_routine = NULL;
    ((csq_irp_fn)csq->remove)(csq, irp);
    struct csq_ctx *ctx;
    csq_of(irp, &ctx);
    csq_unlink(irp, ctx);
    return true;
}

static MS struct irp *IoCsqRemoveNextIrp(struct io_csq *csq, void *peek_ctx)
{
    uint8_t irql = 0;
    ((csq_acquire_fn)csq->acquire)(csq, &irql);
    struct irp *irp = ((csq_peek_fn)csq->peek)(csq, NULL, peek_ctx);
    while (irp && !csq_claim(csq, irp))
        irp = ((csq_peek_fn)csq->peek)(csq, irp, peek_ctx);
    ((csq_release_fn)csq->release)(csq, irql);
    return irp;
}

static MS struct irp *IoCsqRemoveIrp(struct io_csq *csq, struct csq_ctx *ctx)
{
    uint8_t irql = 0;
    ((csq_acquire_fn)csq->acquire)(csq, &irql);
    struct irp *irp = ctx->irp;
    if (irp && !csq_claim(csq, irp))
        irp = NULL;
    ((csq_release_fn)csq->release)(csq, irql);
    return irp;
}

/* ---- data exports */

static void *v_bad_pointer = (void *)0xfffffffffffffff0ull;
static uint8_t v_nls_mb_code_page_tag; /* FALSE: single-byte code page */
static uint8_t v_key_type[0x100], v_token_type[0x100];
static void *v_key_type_ptr = v_key_type, *v_token_type_ptr = v_token_type;
static uint64_t v_hal_dispatch[16];

static MS NTSTATUS hal_query_system_information(void)
{
    return STATUS_NOT_SUPPORTED;
}

static void extra_init(void)
{
    v_hal_dispatch[0] = 4; /* HAL_DISPATCH_VERSION */
    for (int i = 1; i < 16; i++)
        v_hal_dispatch[i] = (uintptr_t)hal_query_system_information;
}

#define NTEXTRA_EXPORTS                                                                                           \
    E(RtlInitializeBitMap), E(RtlClearAllBits), E(RtlSetAllBits), E(RtlSetBits), E(RtlClearBits), E(RtlSetBit),   \
    E(RtlClearBit), E(RtlTestBit), E(RtlAreBitsClear), E(RtlAreBitsSet), E(RtlNumberOfSetBits),                   \
    E(RtlNumberOfClearBits), E(RtlFindClearBits), E(RtlFindSetBits), E(RtlFindClearBitsAndSet),                    \
    E(RtlFindSetBitsAndClear), E(RtlInitializeGenericTableAvl), E(RtlInsertElementGenericTableAvl),               \
    E(RtlInsertElementGenericTableFullAvl), E(RtlLookupElementGenericTableAvl),                                    \
    E(RtlDeleteElementGenericTableAvl), E(RtlEnumerateGenericTableAvl),                                            \
    E(RtlEnumerateGenericTableWithoutSplayingAvl), E(RtlGetElementGenericTableAvl),                                \
    E(RtlNumberGenericTableElementsAvl), E(RtlIsGenericTableEmptyAvl), E(RtlInitializeGenericTable),               \
    E(RtlInsertElementGenericTable), E(RtlLookupElementGenericTable), E(RtlDeleteElementGenericTable),            \
    E(RtlEnumerateGenericTable), E(RtlEnumerateGenericTableWithoutSplaying), E(RtlGetElementGenericTable),        \
    E(RtlNumberGenericTableElements), E(RtlIsGenericTableEmpty), E(RtlUpcaseUnicodeChar),                         \
    E(RtlDowncaseUnicodeChar), E(RtlUpcaseUnicodeString), E(RtlDowncaseUnicodeString),                            \
    E(RtlPrefixUnicodeString), E(RtlCreateUnicodeString), E(RtlDuplicateUnicodeString), E(RtlCopyString),         \
    E(RtlHashUnicodeString), E(RtlUnicodeToMultiByteN), E(RtlMultiByteToUnicodeN),                                \
    A("RtlUnicodeToUTF8N", RtlUnicodeToMultiByteN), E(RtlUnicodeToMultiByteSize), E(FsRtlIsNameInExpression),    \
    E(FsRtlDoesNameContainWildCards), A("wcsncpy", k_wcsncpy), A("strcpy_s", k_strcpy_s),                         \
    A("wcscat_s", k_wcscat_s), A("strcat_s", k_strcat_s),                              \
    E(ExInitializeRundownProtection), E(ExAcquireRundownProtection), E(ExAcquireRundownProtectionEx),            \
    E(ExReleaseRundownProtection), E(ExReleaseRundownProtectionEx), E(ExWaitForRundownProtectionRelease),        \
    E(ExReInitializeRundownProtection), E(ExRundownCompleted), A("ExAcquireRundownProtectionCacheAware", yes),   \
    A("ExReleaseRundownProtectionCacheAware", nothing), E(KeInitializeGuardedMutex),                              \
    A("KeAcquireGuardedMutex", nothing), A("KeReleaseGuardedMutex", nothing),                                     \
    A("KeAcquireGuardedMutexUnsafe", nothing), A("KeReleaseGuardedMutexUnsafe", nothing),                         \
    A("KeTryToAcquireGuardedMutex", yes), A("ExIsResourceAcquiredExclusiveLite", yes),                            \
    A("ExIsResourceAcquiredSharedLite", yes), A("ExConvertExclusiveToSharedLite", nothing),                       \
    A("ExAllocatePoolWithTagPriority", ExAllocatePoolWithTag), E(ZwCreateEvent), A("NtCreateEvent", ZwCreateEvent), \
    E(ZwSetEvent), E(ZwClearEvent), E(ZwResetEvent), A("ZwWaitForSingleObject", zw_wait),                         \
    A("NtWaitForSingleObject", zw_wait), E(IoCreateNotificationEvent), E(IoCreateSynchronizationEvent),           \
    E(ObReferenceObjectByName), E(ObQueryNameString), E(IoEnumerateDeviceObjectList), E(IoGetRelatedDeviceObject), \
    E(ObReferenceObjectSafe), E(ObCloseHandle), A("ObMakeTemporaryObject", nothing),                              \
    E(ZwOpenSymbolicLinkObject), E(ZwQuerySymbolicLinkObject), E(IoVolumeDeviceToDosName),                        \
    A("RtlVolumeDeviceToDosName", IoVolumeDeviceToDosName), E(PsGetThreadProcess), E(PsGetThreadProcessId),       \
    E(IoThreadToProcess), E(IoGetRequestorProcessId), E(PsIsThreadTerminating), E(PsGetProcessSessionId),         \
    E(PsGetCurrentProcessSessionId), E(PsLookupThreadByThreadId), E(IoIsSystemThread), E(IoGetRemainingStackSize), \
    E(IoGetTopLevelIrp), E(IoSetTopLevelIrp), E(KeAreAllApcsDisabled), E(KeInitializeApc), E(KeInsertQueueApc),    \
    E(KeGetCurrentNodeNumber), E(KeQueryNodeActiveAffinity), E(KeQueryLogicalProcessorRelationship),              \
    E(KeRegisterNmiCallback), A("KeDeregisterNmiCallback", status_ok), E(MmIsNonPagedSystemAddressValid),         \
    E(MmCopyMemory), E(MmProtectMdlSystemAddress), E(RtlCaptureStackBackTrace),                                    \
    A("RtlWalkFrameChain", status_ok), A("MmBadPointer", &v_bad_pointer),                                         \
    A("NlsMbCodePageTag", &v_nls_mb_code_page_tag), A("CmKeyObjectType", &v_key_type_ptr),                        \
    A("SeTokenObjectType", &v_token_type_ptr), A("HalDispatchTable", v_hal_dispatch), E(IoCsqInitialize),              \
    E(IoCsqInitializeEx), E(IoCsqInsertIrp), E(IoCsqInsertIrpEx), E(IoCsqRemoveNextIrp), E(IoCsqRemoveIrp)
