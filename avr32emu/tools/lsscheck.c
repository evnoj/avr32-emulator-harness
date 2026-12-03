/* Decodes every instruction in an objdump .lss listing and compares our
 * disassembly against objdump's. Usage: lsscheck file.lss [-v] */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/decode.h"

/* Parses "80000000:\t fe 2b \t..." lines; returns 1 and fills addr/bytes/text. */
static int parse_line(const char *line, uint32_t *addr, uint8_t bytes[4], int *nbytes, char *text, size_t tlen)
{
    const char *p = line;
    while (*p == ' ')
        p++;
    char *end;
    unsigned long a = strtoul(p, &end, 16);
    if (end == p || *end != ':')
        return 0;
    p = end + 1;
    if (*p != '\t')
        return 0;
    p++;
    *nbytes = 0;
    while (*nbytes < 4 && isxdigit((unsigned char)p[0]) && isxdigit((unsigned char)p[1]) && (p[2] == ' ' || p[2] == '\t')) {
        bytes[(*nbytes)++] = (uint8_t)strtoul((char[]){ p[0], p[1], 0 }, NULL, 16);
        p += 3;
    }
    if (*nbytes == 0)
        return 0;
    while (*p == ' ' || *p == '\t')
        p++;
    /* strip "<symbol+0x..>" and trailing whitespace */
    const char *lt = strstr(p, " <");
    size_t n = lt ? (size_t)(lt - p) : strlen(p);
    while (n && isspace((unsigned char)p[n - 1]))
        n--;
    if (n >= tlen)
        n = tlen - 1;
    memcpy(text, p, n);
    text[n] = 0;
    *addr = (uint32_t)a;
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s file.lss [-v]\n", argv[0]);
        return 2;
    }
    int verbose = argc > 2 && !strcmp(argv[2], "-v");
    int hist = argc > 2 && !strcmp(argv[2], "-u");
    static uint32_t used[OPC__COUNT + 1];
    FILE *f = fopen(argv[1], "r");
    if (!f) {
        perror(argv[1]);
        return 2;
    }
    decode_init();

    /* objdump reads 4 bytes even for 2-byte insns, so a 2-byte line needs the
     * next line's bytes to form the word; the low half can't affect a 2-byte
     * match (mask high only) but keep it faithful anyway. */
    char line[1024], prev_line[1024] = "";
    uint32_t total = 0, bad = 0, unknown_both = 0;
    while (fgets(line, sizeof line, f)) {
        uint32_t addr;
        uint8_t b[4] = { 0 };
        int nb;
        char text[256];
        if (!parse_line(line, &addr, b, &nb, text, sizeof text))
            continue;
        if (nb == 2) {
            /* peek the next line for the low halfword */
            long pos = ftell(f);
            uint32_t a2;
            uint8_t b2[4] = { 0 };
            int nb2;
            char t2[256];
            if (fgets(prev_line, sizeof prev_line, f) && parse_line(prev_line, &a2, b2, &nb2, t2, sizeof t2)) {
                b[2] = b2[0];
                b[3] = b2[1];
            }
            fseek(f, pos, SEEK_SET);
        }
        uint32_t word = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
        struct insn in;
        decode(word, &in);
        char ours[256];
        disasm(&in, addr, ours, sizeof ours);
        total++;
        used[in.opc]++;
        if (!strcmp(text, "*unknown*")) {
            /* data words or section-end padding; nothing to compare */
            unknown_both++;
            continue;
        }
        int ok = !strcmp(ours, text) && in.size == nb;
        if (!ok) {
            bad++;
            if (verbose || bad <= 40)
                printf("%08x: %08x  objdump: %-40s ours: %s (size %d vs %d)\n", addr, word, text, ours, nb, in.size);
        }
    }
    if (hist)
        for (int i = 0; i < OPC__COUNT; i++)
            if (used[i])
                printf("%s %u\n", avr32_opcodes[i].name, used[i]);
    printf("%u instructions, %u mismatches, %u objdump-unknown\n", total, bad, unknown_both);
    return bad ? 1 : 0;
}
