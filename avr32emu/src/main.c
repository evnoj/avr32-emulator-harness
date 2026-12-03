#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "bus.h"
#include "cpu.h"
#include "elf.h"
#include "soc.h"
#include "emu.h"

static void usart_tx(struct soc *s, int usart, uint8_t byte)
{
    putchar(byte);
    fflush(stdout);
}

static const struct board_ops default_board = { .usart_tx = usart_tx };

static void usage(void)
{
    fprintf(stderr,
            "usage: avr32emu [options] firmware.elf\n"
            "  -c CYCLES     run for this many cycles (default 100M)\n"
            "  -t            trace every instruction to stderr\n"
            "  -T N          start tracing at instruction N\n"
            "  -u            log unmapped bus accesses\n"
            "  -p            log peripheral register accesses\n"
            "  -s MODULE     serve the harness command protocol on stdin (ansible|teletype|auto)\n");
    exit(2);
}

/* Which firmware an ELF holds, from a symbol only that firmware defines. */
static const char *detect_module(const char *path)
{
    static const struct { const char *sym, *module; } marks[] = {
        { "tele_tick", "teletype" },
        { "ansible_mode", "ansible" },
    };
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *d = malloc((size_t)n + 1);
    const char *found = NULL;
    if (d && fread(d, 1, (size_t)n, f) == (size_t)n) {
        for (size_t m = 0; m < sizeof marks / sizeof marks[0] && !found; m++) {
            /* a whole entry of a string table: NUL name NUL */
            size_t len = strlen(marks[m].sym) + 2;
            char key[64] = { 0 };
            memcpy(key + 1, marks[m].sym, len - 2);
            for (long i = 0; i + (long)len <= n; i++)
                if (d[i] == 0 && !memcmp(d + i, key, len)) {
                    found = marks[m].module;
                    break;
                }
        }
    }
    free(d);
    fclose(f);
    return found;
}

int main(int argc, char **argv)
{
    uint64_t cycles = 100000000;
    bool trace = false, log_unmapped = false, log_periph = false;
    uint64_t trace_from = 0;
    const char *serve = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:tT:uphs:")) != -1) {
        switch (opt) {
        case 'c': cycles = strtoull(optarg, NULL, 0); break;
        case 't': trace = true; break;
        case 'T': trace = true; trace_from = strtoull(optarg, NULL, 0); break;
        case 'u': log_unmapped = true; break;
        case 'p': log_periph = true; break;
        case 's': serve = optarg; break;
        default: usage();
        }
    }
    if (optind != argc - 1)
        usage();

    struct soc *soc = soc_new();
    soc->bus->log_unmapped = log_unmapped;
    soc->log_periph = log_periph;
    soc->board = &default_board;
    soc->cpu->trace = trace;
    soc->cpu->trace_from = trace_from;
    if (serve) {
        if (!strcmp(serve, "auto"))
            serve = detect_module(argv[optind]);
        const struct board *board = !serve ? NULL : !strcmp(serve, "ansible") ? &board_ansible : !strcmp(serve, "teletype") ? &board_teletype : NULL;
        if (!board) {
            fprintf(stderr, "%s: %s\n", argv[optind], serve ? "unknown module" : "not a teletype or ansible firmware ELF");
            return 2;
        }
        struct emu *e = emu_new(soc, argv[optind], board);
        if (!e)
            return 1;
        emu_command_loop(e, stdin);
        return 0;
    }
    struct elf_info elf;
    if (elf_load(argv[optind], soc->bus, &elf))
        return 1;
    soc->elf = &elf;

    soc_run(soc, cycles);

    struct cpu *c = soc->cpu;
    uint32_t off;
    const char *sym = elf_symbolize(&elf, c->r[15], &off);
    fprintf(stderr, "\nstopped: %s\n", c->stop ? c->stop_msg : "cycle budget exhausted");
    fprintf(stderr, "pc=%08x <%s+0x%x>\n", c->r[15], sym ? sym : "?", sym ? off : 0);
    cpu_dump(c);
    fprintf(stderr, "unmapped bus accesses: %" PRIu64 " reads, %" PRIu64 " writes\n", soc->bus->unmapped_reads,
            soc->bus->unmapped_writes);
    soc_report(soc);
    if (c->stop == STOP_HOST)
        return c->exit_code;
    return c->stop ? 1 : 0;
}
