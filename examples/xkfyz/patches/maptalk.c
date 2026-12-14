/* maptalk.c - Unity Mono arm32 dialog lookup accelerator.
 * Export: void *xk_lookup(void *manager, void *id)
 * Returns matched node; NULL = normal miss (not present in table);
 * (void*)1 = any anomaly, caller must fall back to the original loop.
 * All reads are little-endian byte-wise; no libc, no division, no pointers stored. */

#if !defined(__arm__) || defined(__aarch64__) || defined(__arm64__)
#error "maptalk.c must only be compiled for 32-bit ARM"
#endif

__attribute__((visibility("hidden")))
void *xk_lookup(void *manager, void *id);

#define XK_SLOTS 32768u
#define XK_MASK (XK_SLOTS - 1u)
#define XK_MAXFILL ((XK_SLOTS * 3u) / 4u)
#define XK_MAXSTR 1024u

static unsigned int xk_rd32(const void *p)
{
    const unsigned char *b = (const unsigned char *)p;
    return (unsigned int)b[0] | ((unsigned int)b[1] << 8) |
           ((unsigned int)b[2] << 16) | ((unsigned int)b[3] << 24);
}

static unsigned int xk_str_len(const void *s)
{
    return xk_rd32((const unsigned char *)s + 8);
}

/* id string is usable: has data and a sane length (len=0 is a valid empty id). */
static int xk_str_ok(const void *s)
{
    unsigned int len;
    if (!s)
        return 0;
    len = xk_str_len(s);
    if (len > XK_MAXSTR)
        return 0;
    return 1;
}

static unsigned int xk_fnv(const void *s)
{
    const unsigned char *b = (const unsigned char *)s + 12;
    unsigned int len = xk_str_len(s);
    unsigned int h = 2166136261u;
    unsigned int i;
    for (i = 0; i < len; i++) {
        unsigned int c = (unsigned int)b[0] | ((unsigned int)b[1] << 8);
        b += 2;
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static int xk_str_eq(const void *a, const void *b)
{
    unsigned int la = xk_str_len(a);
    unsigned int lb = xk_str_len(b);
    const unsigned char *pa, *pb;
    unsigned int i;
    if (la != lb)
        return 0;
    pa = (const unsigned char *)a + 12;
    pb = (const unsigned char *)b + 12;
    for (i = 0; i < la; i++) {
        unsigned int ca = (unsigned int)pa[0] | ((unsigned int)pa[1] << 8);
        unsigned int cb = (unsigned int)pb[0] | ((unsigned int)pb[1] << 8);
        pa += 2;
        pb += 2;
        if (ca != cb)
            return 0;
    }
    return 1;
}

static unsigned int xk_tab[XK_SLOTS];
static unsigned int xk_fill;
static unsigned int xk_saved_count;
static unsigned int xk_saved_version;
static int xk_busy;

/* Full clear: next call rebuilds the whole table. */
static void xk_reset(void)
{
    unsigned int i;
    for (i = 0; i < XK_SLOTS; i++)
        xk_tab[i] = 0;
    xk_fill = 0;
    xk_saved_count = 0;
    xk_saved_version = 0;
}

/* Insert node index; keeps the earliest entry on duplicate id. 0 = failure. */
static int xk_insert(const void *arr, unsigned int idx)
{
    const void *node = (const void *)xk_rd32((const unsigned char *)arr + 16 + idx * 4);
    const void *str;
    unsigned int h, slot, probe;
    if (!node)
        return 0;
    str = (const void *)xk_rd32((const unsigned char *)node + 8);
    if (!xk_str_ok(str))
        return 0;
    h = xk_fnv(str);
    slot = h & XK_MASK;
    for (probe = 0; probe < XK_SLOTS; probe++) {
        unsigned int v = xk_tab[slot];
        const void *cur, *cstr;
        if (v == 0) {
            if (xk_fill + 1 > XK_MAXFILL)
                return 0;
            xk_tab[slot] = idx + 1u;
            xk_fill++;
            return 1;
        }
        if (v - 1u >= idx)
            return 0; /* stale slot at/beyond current scan head */
        cur = (const void *)xk_rd32((const unsigned char *)arr + 16 + (v - 1u) * 4);
        if (!cur)
            return 0;
        cstr = (const void *)xk_rd32((const unsigned char *)cur + 8);
        if (!xk_str_ok(cstr))
            return 0;
        if (xk_str_eq(cstr, str))
            return 1; /* duplicate id: keep earliest */
        slot = (slot + 1u) & XK_MASK;
    }
    return 0;
}

void *xk_lookup(void *manager, void *id)
{
    void *list, *arr, *res;
    unsigned int count, version, i, h, slot, v;
    unsigned int rebuild = 0;

    if (!manager || !id)
        return (void *)1;
    if (!xk_str_ok(id))
        return (void *)1;
    /* Non-blocking busy guard; reentrant caller sees busy without release. */
    if (__atomic_exchange_n(&xk_busy, 1, __ATOMIC_ACQUIRE))
        return (void *)1;

    list = (void *)xk_rd32((const unsigned char *)manager + 8);
    if (!list) {
        __atomic_store_n(&xk_busy, 0, __ATOMIC_RELEASE);
        return (void *)1;
    }
    arr = (void *)xk_rd32((const unsigned char *)list + 8);
    count = xk_rd32((const unsigned char *)list + 12);
    version = xk_rd32((const unsigned char *)list + 16);
    if (!arr || count == 0 || count > 24576u ||
        count > xk_rd32((const unsigned char *)arr + 12)) {
        __atomic_store_n(&xk_busy, 0, __ATOMIC_RELEASE);
        return (void *)1;
    }

    /* count and version must advance in lockstep (delta equal); a shrink of
     * count always forces a full rebuild. */
    if (version - xk_saved_version != count - xk_saved_count)
        rebuild = 1;
    if (count < xk_saved_count)
        rebuild = 1;

    if (rebuild)
        xk_reset();

    /* Incremental add of new elements. */
    for (i = xk_saved_count; i < count; i++) {
        if (!xk_insert(arr, i)) {
            xk_reset(); /* force full rebuild next call */
            __atomic_store_n(&xk_busy, 0, __ATOMIC_RELEASE);
            return (void *)1;
        }
    }
    xk_saved_count = count;
    xk_saved_version = version;

    h = xk_fnv(id);
    slot = h & XK_MASK;
    res = 0;
    for (i = 0; i < XK_SLOTS; i++) {
        void *node;
        const void *nstr;
        v = xk_tab[slot];
        if (v == 0)
            break;
        if (v - 1u >= count) {
            /* stale/out-of-range slot: table is inconsistent, reset */
            xk_reset();
            __atomic_store_n(&xk_busy, 0, __ATOMIC_RELEASE);
            return (void *)1;
        }
        node = (void *)xk_rd32((const unsigned char *)arr + 16 + (v - 1u) * 4);
        nstr = node ? (const void *)xk_rd32((const unsigned char *)node + 8) : 0;
        if (!node || !xk_str_ok(nstr)) {
            /* unreadable occupant: table is inconsistent, reset */
            xk_reset();
            __atomic_store_n(&xk_busy, 0, __ATOMIC_RELEASE);
            return (void *)1;
        }
        if (xk_str_eq(nstr, id)) {
            res = node;
            break;
        }
        slot = (slot + 1u) & XK_MASK;
    }

    __atomic_store_n(&xk_busy, 0, __ATOMIC_RELEASE);
    return res;
}
