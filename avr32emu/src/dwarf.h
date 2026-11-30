#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Just enough DWARF 2 to lay out C variables: struct/union members, base
 * types, arrays, pointers, enums, typedefs, and the addresses of globals. */

enum dw_kind { DW_BASE, DW_STRUCT, DW_UNION, DW_ARRAY, DW_POINTER, DW_ENUM, DW_VOID };

struct dw_type;

struct dw_member {
    const char *name;
    uint32_t offset;
    const struct dw_type *type;
};

struct dw_type {
    enum dw_kind kind;
    const char *name;        /* struct tag, typedef name or base type name; may be NULL */
    uint32_t size;           /* bytes */
    bool is_signed;          /* base types */
    bool is_bool;
    const struct dw_type *elem;   /* arrays and pointers */
    uint32_t count;          /* array element count */
    struct dw_member *members;
    int nmembers;
};

struct dwarf;

struct dwarf *dwarf_load(const uint8_t *info, size_t info_len, const uint8_t *abbrev, size_t abbrev_len,
                         const uint8_t *str, size_t str_len);
/* a global or file-static variable: address and type */
bool dwarf_variable(const struct dwarf *d, const char *name, uint32_t *addr, const struct dw_type **type);
const struct dw_type *dwarf_struct(const struct dwarf *d, const char *name);
const struct dw_member *dw_type_member(const struct dw_type *t, const char *name);
/* resolves "a.b[3].c" against a variable; returns false if any step fails */
bool dwarf_resolve(const struct dwarf *d, const char *expr, uint32_t *addr, const struct dw_type **type);
