#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dwarf.h"

enum {
    DW_TAG_array_type = 0x01, DW_TAG_enumeration_type = 0x04, DW_TAG_member = 0x0d, DW_TAG_pointer_type = 0x0f,
    DW_TAG_compile_unit = 0x11, DW_TAG_structure_type = 0x13, DW_TAG_subroutine_type = 0x15, DW_TAG_typedef = 0x16,
    DW_TAG_union_type = 0x17, DW_TAG_subrange_type = 0x21, DW_TAG_base_type = 0x24, DW_TAG_const_type = 0x26,
    DW_TAG_variable = 0x34, DW_TAG_volatile_type = 0x35,
};
enum {
    DW_AT_sibling = 0x01, DW_AT_location = 0x02, DW_AT_name = 0x03, DW_AT_byte_size = 0x0b, DW_AT_upper_bound = 0x2f,
    DW_AT_data_member_location = 0x38, DW_AT_declaration = 0x3c, DW_AT_encoding = 0x3e, DW_AT_external = 0x3f,
    DW_AT_type = 0x49,
};
enum {
    DW_FORM_addr = 0x01, DW_FORM_block2 = 0x03, DW_FORM_block4 = 0x04, DW_FORM_data2 = 0x05, DW_FORM_data4 = 0x06,
    DW_FORM_data8 = 0x07, DW_FORM_string = 0x08, DW_FORM_block = 0x09, DW_FORM_block1 = 0x0a, DW_FORM_data1 = 0x0b,
    DW_FORM_flag = 0x0c, DW_FORM_sdata = 0x0d, DW_FORM_strp = 0x0e, DW_FORM_udata = 0x0f, DW_FORM_ref_addr = 0x10,
    DW_FORM_ref1 = 0x11, DW_FORM_ref2 = 0x12, DW_FORM_ref4 = 0x13, DW_FORM_ref8 = 0x14, DW_FORM_ref_udata = 0x15,
    DW_FORM_indirect = 0x16,
};
enum { DW_ATE_boolean = 0x02, DW_ATE_signed = 0x05, DW_ATE_signed_char = 0x06, DW_ATE_unsigned = 0x07, DW_ATE_unsigned_char = 0x08 };

struct die {
    uint32_t offset;       /* within .debug_info */
    uint16_t tag;
    bool has_children;
    const char *name;
    uint32_t type_ref;     /* absolute .debug_info offset, 0 if none */
    uint32_t byte_size;
    uint32_t member_loc;
    uint32_t upper_bound;
    bool has_upper_bound;
    uint32_t encoding;
    uint32_t location;     /* DW_OP_addr value for variables */
    bool has_location, external, declaration;
    int parent, first_child, next_sibling;   /* indexes, -1 if none */
    struct dw_type *type;  /* lazily built for type DIEs */
};

struct abbrev_attr { uint32_t at, form; };
struct abbrev {
    uint32_t code, tag;
    bool children;
    struct abbrev_attr *attrs;
    int nattrs;
};

struct dwarf {
    const uint8_t *info, *str;
    size_t info_len, str_len;
    struct die *dies;
    int ndies, cap;
    /* offset → die index map (sorted by offset = creation order) */
};

static uint32_t rd_u(const uint8_t *p, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++)
        v = v << 8 | p[i];
    return v;
}

static uint64_t rd_uleb(const uint8_t **pp)
{
    uint64_t v = 0;
    int shift = 0;
    for (;;) {
        uint8_t b = *(*pp)++;
        v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80))
            return v;
    }
}

static int64_t rd_sleb(const uint8_t **pp)
{
    int64_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = *(*pp)++;
        v |= (int64_t)(b & 0x7f) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 64 && (b & 0x40))
        v |= -((int64_t)1 << shift);
    return v;
}

/* parses one abbreviation table into a code-indexed array */
static struct abbrev *parse_abbrevs(const uint8_t *p, const uint8_t *end, int *count)
{
    int cap = 64, n = 0;
    struct abbrev *tab = calloc((size_t)cap, sizeof *tab);
    while (p < end) {
        uint64_t code = rd_uleb(&p);
        if (!code)
            break;
        struct abbrev a = { .code = (uint32_t)code };
        a.tag = (uint32_t)rd_uleb(&p);
        a.children = *p++;
        int acap = 8;
        a.attrs = malloc((size_t)acap * sizeof *a.attrs);
        for (;;) {
            uint32_t at = (uint32_t)rd_uleb(&p), form = (uint32_t)rd_uleb(&p);
            if (!at && !form)
                break;
            if (a.nattrs == acap)
                a.attrs = realloc(a.attrs, (size_t)(acap *= 2) * sizeof *a.attrs);
            a.attrs[a.nattrs++] = (struct abbrev_attr){ at, form };
        }
        if ((int)code >= cap) {
            int ncap = cap;
            while ((int)code >= ncap)
                ncap *= 2;
            tab = realloc(tab, (size_t)ncap * sizeof *tab);
            memset(tab + cap, 0, (size_t)(ncap - cap) * sizeof *tab);
            cap = ncap;
        }
        tab[code] = a;
        if ((int)code + 1 > n)
            n = (int)code + 1;
    }
    *count = n;
    return tab;
}

struct attr_val {
    uint64_t u;
    const char *s;
    const uint8_t *block;
    size_t block_len;
    bool is_ref;
};

static bool read_form(struct dwarf *d, const uint8_t **pp, uint32_t form, uint32_t cu_off, struct attr_val *v)
{
    const uint8_t *p = *pp;
    memset(v, 0, sizeof *v);
    switch (form) {
    case DW_FORM_addr: case DW_FORM_data4: v->u = rd_u(p, 4); p += 4; break;
    case DW_FORM_data2: v->u = rd_u(p, 2); p += 2; break;
    case DW_FORM_data1: case DW_FORM_flag: v->u = *p++; break;
    case DW_FORM_data8: v->u = (uint64_t)rd_u(p, 4) << 32 | rd_u(p + 4, 4); p += 8; break;
    case DW_FORM_sdata: v->u = (uint64_t)rd_sleb(&p); break;
    case DW_FORM_udata: v->u = rd_uleb(&p); break;
    case DW_FORM_string: v->s = (const char *)p; p += strlen((const char *)p) + 1; break;
    case DW_FORM_strp: {
        uint32_t off = rd_u(p, 4);
        p += 4;
        v->s = off < d->str_len ? (const char *)d->str + off : "";
        break;
    }
    case DW_FORM_block1: v->block_len = *p++; v->block = p; p += v->block_len; break;
    case DW_FORM_block2: v->block_len = rd_u(p, 2); p += 2; v->block = p; p += v->block_len; break;
    case DW_FORM_block4: v->block_len = rd_u(p, 4); p += 4; v->block = p; p += v->block_len; break;
    case DW_FORM_block: v->block_len = (size_t)rd_uleb(&p); v->block = p; p += v->block_len; break;
    case DW_FORM_ref1: v->u = cu_off + *p++; v->is_ref = true; break;
    case DW_FORM_ref2: v->u = cu_off + rd_u(p, 2); p += 2; v->is_ref = true; break;
    case DW_FORM_ref4: v->u = cu_off + rd_u(p, 4); p += 4; v->is_ref = true; break;
    case DW_FORM_ref8: v->u = cu_off + rd_u(p + 4, 4); p += 8; v->is_ref = true; break;
    case DW_FORM_ref_udata: v->u = cu_off + rd_uleb(&p); v->is_ref = true; break;
    case DW_FORM_ref_addr: v->u = rd_u(p, 4); p += 4; v->is_ref = true; break;
    case DW_FORM_indirect: {
        uint32_t f = (uint32_t)rd_uleb(&p);
        *pp = p;
        return read_form(d, pp, f, cu_off, v);
    }
    default:
        return false;
    }
    *pp = p;
    return true;
}

/* value of a simple location/member-location expression */
static uint32_t eval_block(const uint8_t *b, size_t n)
{
    if (!n)
        return 0;
    const uint8_t *p = b + 1;
    if (b[0] == 0x23)       /* DW_OP_plus_uconst */
        return (uint32_t)rd_uleb(&p);
    if (b[0] == 0x03 && n >= 5)   /* DW_OP_addr */
        return rd_u(b + 1, 4);
    return 0;
}

static int add_die(struct dwarf *d, const struct die *die)
{
    if (d->ndies == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 4096;
        d->dies = realloc(d->dies, (size_t)d->cap * sizeof *d->dies);
    }
    d->dies[d->ndies] = *die;
    return d->ndies++;
}

struct dwarf *dwarf_load(const uint8_t *info, size_t info_len, const uint8_t *abbrev, size_t abbrev_len,
                         const uint8_t *str, size_t str_len)
{
    struct dwarf *d = calloc(1, sizeof *d);
    d->info = info;
    d->info_len = info_len;
    d->str = str;
    d->str_len = str_len;
    size_t off = 0;
    while (off + 11 <= info_len) {
        uint32_t unit_len = rd_u(info + off, 4), version = rd_u(info + off + 4, 2), abbrev_off = rd_u(info + off + 6, 4);
        uint8_t addr_size = info[off + 10];
        size_t cu_off = off, cu_end = off + 4 + unit_len;
        if (version != 2 || addr_size != 4 || cu_end > info_len || abbrev_off >= abbrev_len) {
            fprintf(stderr, "dwarf: unsupported unit at %zu (version %u)\n", off, version);
            break;
        }
        int nabbr;
        struct abbrev *abbrevs = parse_abbrevs(abbrev + abbrev_off, abbrev + abbrev_len, &nabbr);
        const uint8_t *p = info + off + 11;
        /* parent stack by nesting */
        int stack[64], depth = 0, last[64];
        stack[0] = -1;
        last[0] = -1;
        while (p < info + cu_end) {
            uint32_t die_off = (uint32_t)(p - info);
            uint64_t code = rd_uleb(&p);
            if (!code) {
                if (depth > 0)
                    depth--;
                continue;
            }
            if ((int)code >= nabbr || !abbrevs[code].code) {
                fprintf(stderr, "dwarf: bad abbrev code %llu at %u\n", (unsigned long long)code, die_off);
                break;
            }
            const struct abbrev *a = &abbrevs[code];
            struct die die = { .offset = die_off, .tag = (uint16_t)a->tag, .has_children = a->children,
                               .parent = stack[depth], .first_child = -1, .next_sibling = -1 };
            bool ok = true;
            for (int i = 0; i < a->nattrs && ok; i++) {
                struct attr_val v;
                ok = read_form(d, &p, a->attrs[i].form, (uint32_t)cu_off, &v);
                if (!ok)
                    break;
                switch (a->attrs[i].at) {
                case DW_AT_name: die.name = v.s; break;
                case DW_AT_type: die.type_ref = (uint32_t)v.u; break;
                case DW_AT_byte_size: die.byte_size = (uint32_t)v.u; break;
                case DW_AT_data_member_location: die.member_loc = v.block ? eval_block(v.block, v.block_len) : (uint32_t)v.u; break;
                case DW_AT_upper_bound: die.upper_bound = (uint32_t)v.u; die.has_upper_bound = true; break;
                case DW_AT_encoding: die.encoding = (uint32_t)v.u; break;
                case DW_AT_external: die.external = v.u != 0; break;
                case DW_AT_declaration: die.declaration = v.u != 0; break;
                case DW_AT_location:
                    if (v.block && v.block[0] == 0x03) {
                        die.location = eval_block(v.block, v.block_len);
                        die.has_location = true;
                    }
                    break;
                }
            }
            if (!ok) {
                fprintf(stderr, "dwarf: unsupported form in DIE at %u\n", die_off);
                break;
            }
            int idx = add_die(d, &die);
            if (last[depth] >= 0)
                d->dies[last[depth]].next_sibling = idx;
            else if (stack[depth] >= 0)
                d->dies[stack[depth]].first_child = idx;
            last[depth] = idx;
            if (a->children && depth < 63) {
                depth++;
                stack[depth] = idx;
                last[depth] = -1;
            }
        }
        for (int i = 0; i < nabbr; i++)
            free(abbrevs[i].attrs);
        free(abbrevs);
        off = cu_end;
    }
    return d;
}

static int find_die(const struct dwarf *d, uint32_t offset)
{
    int lo = 0, hi = d->ndies - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (d->dies[mid].offset == offset)
            return mid;
        if (d->dies[mid].offset < offset)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static const struct dw_type *build_type(struct dwarf *d, int idx);

static const struct dw_type *type_of_ref(struct dwarf *d, uint32_t ref)
{
    static const struct dw_type void_type = { .kind = DW_VOID, .name = "void" };
    if (!ref)
        return &void_type;
    int idx = find_die(d, ref);
    return idx < 0 ? &void_type : build_type(d, idx);
}

static const struct dw_type *build_type(struct dwarf *d, int idx)
{
    struct die *die = &d->dies[idx];
    if (die->type)
        return die->type;
    struct dw_type *t = calloc(1, sizeof *t);
    die->type = t;   /* set early: self-referential structs via pointers */
    t->name = die->name;
    t->size = die->byte_size;
    switch (die->tag) {
    case DW_TAG_base_type:
        t->kind = DW_BASE;
        t->is_signed = die->encoding == DW_ATE_signed || die->encoding == DW_ATE_signed_char;
        t->is_bool = die->encoding == DW_ATE_boolean;
        break;
    case DW_TAG_enumeration_type:
        t->kind = DW_ENUM;
        if (!t->size) t->size = 4;
        break;
    case DW_TAG_pointer_type:
        t->kind = DW_POINTER;
        t->size = 4;
        t->elem = type_of_ref(d, die->type_ref);
        break;
    case DW_TAG_typedef: case DW_TAG_const_type: case DW_TAG_volatile_type: {
        /* transparent: share the target's layout but keep a typedef name */
        const struct dw_type *inner = type_of_ref(d, die->type_ref);
        *t = *inner;
        if (die->tag == DW_TAG_typedef && die->name)
            t->name = die->name;
        break;
    }
    case DW_TAG_array_type: {
        t->kind = DW_ARRAY;
        t->elem = type_of_ref(d, die->type_ref);
        /* multi-dimensional arrays nest: build inner dimensions from the last subrange */
        uint32_t dims[8];
        int ndims = 0;
        for (int c = die->first_child; c >= 0 && ndims < 8; c = d->dies[c].next_sibling)
            if (d->dies[c].tag == DW_TAG_subrange_type)
                dims[ndims++] = d->dies[c].has_upper_bound ? d->dies[c].upper_bound + 1 : 0;
        const struct dw_type *elem = t->elem;
        for (int i = ndims - 1; i > 0; i--) {
            struct dw_type *inner = calloc(1, sizeof *inner);
            inner->kind = DW_ARRAY;
            inner->elem = elem;
            inner->count = dims[i];
            inner->size = elem->size * dims[i];
            elem = inner;
        }
        t->elem = elem;
        t->count = ndims ? dims[0] : 0;
        t->size = elem->size * t->count;
        break;
    }
    case DW_TAG_structure_type: case DW_TAG_union_type: {
        t->kind = die->tag == DW_TAG_structure_type ? DW_STRUCT : DW_UNION;
        int n = 0;
        for (int c = die->first_child; c >= 0; c = d->dies[c].next_sibling)
            if (d->dies[c].tag == DW_TAG_member)
                n++;
        t->members = calloc((size_t)n, sizeof *t->members);
        for (int c = die->first_child; c >= 0; c = d->dies[c].next_sibling) {
            if (d->dies[c].tag != DW_TAG_member)
                continue;
            t->members[t->nmembers++] = (struct dw_member){ d->dies[c].name, d->dies[c].member_loc, type_of_ref(d, d->dies[c].type_ref) };
        }
        break;
    }
    default:
        t->kind = DW_VOID;
    }
    return t;
}

bool dwarf_variable(const struct dwarf *dc, const char *name, uint32_t *addr, const struct dw_type **type)
{
    struct dwarf *d = (struct dwarf *)dc;
    int best = -1;
    for (int i = 0; i < d->ndies; i++) {
        const struct die *die = &d->dies[i];
        if (die->tag != DW_TAG_variable || !die->name || !die->has_location || strcmp(die->name, name))
            continue;
        /* only CU-level variables (globals and file statics) */
        if (die->parent < 0 || d->dies[die->parent].tag != DW_TAG_compile_unit)
            continue;
        if (best < 0 || (die->external && !d->dies[best].external))
            best = i;
    }
    if (best < 0)
        return false;
    *addr = d->dies[best].location;
    *type = type_of_ref(d, d->dies[best].type_ref);
    return true;
}

const struct dw_type *dwarf_struct(const struct dwarf *dc, const char *name)
{
    struct dwarf *d = (struct dwarf *)dc;
    for (int i = 0; i < d->ndies; i++) {
        const struct die *die = &d->dies[i];
        if ((die->tag == DW_TAG_structure_type || die->tag == DW_TAG_typedef) && die->name && !die->declaration &&
            !strcmp(die->name, name))
            return build_type(d, i);
    }
    return NULL;
}

const struct dw_member *dw_type_member(const struct dw_type *t, const char *name)
{
    if (!t || (t->kind != DW_STRUCT && t->kind != DW_UNION))
        return NULL;
    for (int i = 0; i < t->nmembers; i++)
        if (t->members[i].name && !strcmp(t->members[i].name, name))
            return &t->members[i];
    return NULL;
}

bool dwarf_resolve(const struct dwarf *d, const char *expr, uint32_t *addr, const struct dw_type **type)
{
    char buf[256];
    snprintf(buf, sizeof buf, "%s", expr);
    char *p = buf, *tok = p;
    while (*p && *p != '.' && *p != '[')
        p++;
    char sep = *p;
    *p = 0;
    if (!dwarf_variable(d, tok, addr, type))
        return false;
    while (sep) {
        if (sep == '.') {
            tok = ++p;
            while (*p && *p != '.' && *p != '[')
                p++;
            sep = *p;
            *p = 0;
            const struct dw_member *m = dw_type_member(*type, tok);
            if (!m)
                return false;
            *addr += m->offset;
            *type = m->type;
        } else {
            char *end;
            unsigned long i = strtoul(p + 1, &end, 10);
            if (*end != ']' || (*type)->kind != DW_ARRAY || !(*type)->elem)
                return false;
            *addr += (uint32_t)i * (*type)->elem->size;
            *type = (*type)->elem;
            p = end + 1;
            sep = *p;
        }
    }
    return true;
}
