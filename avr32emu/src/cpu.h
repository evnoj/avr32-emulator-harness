#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "bus.h"
#include "decode.h"

/* Status register bits */
#define SR_C   (1u << 0)
#define SR_Z   (1u << 1)
#define SR_N   (1u << 2)
#define SR_V   (1u << 3)
#define SR_Q   (1u << 4)
#define SR_L   (1u << 5)
#define SR_T   (1u << 14)
#define SR_R   (1u << 15)
#define SR_GM  (1u << 16)
#define SR_I0M (1u << 17)
#define SR_I1M (1u << 18)
#define SR_I2M (1u << 19)
#define SR_I3M (1u << 20)
#define SR_EM  (1u << 21)
#define SR_M_SHIFT 22
#define SR_M_MASK  (7u << SR_M_SHIFT)
#define SR_D   (1u << 26)
#define SR_DM  (1u << 27)

enum cpu_mode { MODE_APP = 0, MODE_SUP = 1, MODE_INT0 = 2, MODE_INT1 = 3, MODE_INT2 = 4, MODE_INT3 = 5, MODE_EXC = 6, MODE_NMI = 7 };

/* Exception vector offsets from EVBA */
enum exc {
    EXC_UNRECOVERABLE = 0x00, EXC_TLB_MULTIPLE = 0x04, EXC_BUS_ERROR_DATA = 0x08, EXC_BUS_ERROR_INSN = 0x0c,
    EXC_NMI = 0x10, EXC_INSN_ADDR = 0x14, EXC_ITLB_PROT = 0x18, EXC_BREAKPOINT = 0x1c, EXC_ILLEGAL_OPCODE = 0x20,
    EXC_UNIMPLEMENTED = 0x24, EXC_PRIVILEGE = 0x28, EXC_FP = 0x2c, EXC_COPROC_ABSENT = 0x30,
    EXC_DATA_ADDR_READ = 0x34, EXC_DATA_ADDR_WRITE = 0x38, EXC_SCALL = 0x100,
};

/* System register numbers (address / 4) */
enum sysreg {
    SYSREG_SR = 0, SYSREG_EVBA = 1, SYSREG_ACBA = 2, SYSREG_CPUCR = 3, SYSREG_ECR = 4,
    SYSREG_RSR_SUP = 5, SYSREG_RSR_INT0 = 6, SYSREG_RSR_INT1 = 7, SYSREG_RSR_INT2 = 8, SYSREG_RSR_INT3 = 9,
    SYSREG_RSR_EX = 10, SYSREG_RSR_NMI = 11, SYSREG_RSR_DBG = 12,
    SYSREG_RAR_SUP = 13, SYSREG_RAR_INT0 = 14, SYSREG_RAR_INT1 = 15, SYSREG_RAR_INT2 = 16, SYSREG_RAR_INT3 = 17,
    SYSREG_RAR_EX = 18, SYSREG_RAR_NMI = 19, SYSREG_RAR_DBG = 20,
    SYSREG_JECR = 21, SYSREG_JOSP = 22, SYSREG_JAVA_LV0 = 23,
    SYSREG_CONFIG0 = 64, SYSREG_CONFIG1 = 65, SYSREG_COUNT = 66, SYSREG_COMPARE = 67,
    SYSREG_TLBEHI = 68, SYSREG_TLBELO = 69, SYSREG_PTBR = 70, SYSREG_TLBEAR = 71, SYSREG_MMUCR = 72,
    SYSREG_TLBARLO = 73, SYSREG_TLBARHI = 74, SYSREG_PCCNT = 75, SYSREG_PCNT0 = 76, SYSREG_PCNT1 = 77,
    SYSREG_PCCR = 78, SYSREG_BEAR = 79,
    SYSREG__COUNT = 256,
};

enum cpu_stop {
    STOP_NONE = 0,
    STOP_BREAKPOINT,      /* breakpoint instruction */
    STOP_UNIMPLEMENTED,   /* emulator doesn't implement this instruction */
    STOP_DOUBLE_FAULT,    /* exception while EM set */
    STOP_HOST,            /* requested by the host (e.g. a watchpoint) */
};

struct cpu;

/* A hook runs before the instruction at its address. To emulate a firmware
 * function it reads arguments from r12..r8, then returns (set r12 and pc = lr)
 * or tail-calls another function (pc = target) and reports HOOK_HANDLED. A hook
 * that only observes reports HOOK_CONTINUE and the instruction executes. */
enum { HOOK_HANDLED = 0, HOOK_CONTINUE = 1 };
typedef int (*cpu_hook_fn)(struct cpu *c, void *ctx);
#define CPU_HOOK_MAX 64
#define CPU_HOOK_FILTER_BITS 4096
struct cpu_hook { uint32_t addr; cpu_hook_fn fn; void *ctx; };

/* Interrupt source: the INTC answers "is there a pending INTn and which
 * autovector". level -1 means none. */
struct irq_source {
    int (*pending)(void *ctx, uint32_t sr, uint32_t *autovector);
    void *ctx;
    const uint64_t *any_pending;   /* nonzero while any request line is active */
};

/* Bug probes: things the hardware tolerates silently or dies on. */
#define PROBE_MAX_EVENTS 64
struct probe_event {
    uint8_t kind;          /* enum probe_kind */
    uint8_t exc;           /* exception offset for PROBE_EXCEPTION */
    uint32_t pc, addr, value;
    uint64_t cycles;
    uint32_t count;        /* repeats of the same (kind, pc) */
};
enum probe_kind { PROBE_EXCEPTION = 1, PROBE_NULL_ACCESS, PROBE_DIV_ZERO, PROBE_FLASH_WRITE, PROBE_EVENT_DROP };

struct probes {
    bool enabled;          /* log faults and continue instead of stopping */
    struct probe_event events[PROBE_MAX_EVENTS];
    int nevents;
    uint64_t total[8];
    uint32_t stack_min;    /* lowest sp seen */
    uint32_t stack_min_pc;
    uint32_t stack_limit;  /* bottom of the stack region (from the ELF) */
    uint64_t irq_entered;  /* cycle of the last interrupt entry, 0 if none */
    uint64_t max_irq_cycles;
    uint32_t max_irq_pc;
};

struct cpu {
    struct probes probes;
    uint32_t r[16];        /* r13 = sp (current bank), r14 = lr, r15 = pc */
    uint32_t sr;
    uint32_t sp_app, sp_sys;   /* banked stack pointers; the inactive one lives here */
    uint32_t sysreg[SYSREG__COUNT];
    uint64_t cycles;
    uint64_t insns;
    uint64_t irqs_taken[4];
    uint64_t exceptions_taken;
    bool sleeping;
    bool stop_on_breakpoint;
    bool probe_skip;       /* probe mode: the faulting instruction is skipped */
    int sleep_mode;
    enum cpu_stop stop;
    int exit_code;
    char stop_msg[160];
    struct bus *bus;
    struct irq_source irq;

    /* execution state for the current instruction */
    uint32_t pc;           /* address of the executing instruction */
    bool pc_written;

    /* decode cache for flash */
    struct insn *icache;
    uint32_t icache_gen;

    struct cpu_hook hooks[CPU_HOOK_MAX];
    int nhooks;
    uint8_t hook_filter[CPU_HOOK_FILTER_BITS / 8];   /* may-have-hook bitmap over pc */

    /* tracing */
    bool trace;
    uint64_t trace_from;
};

struct cpu *cpu_new(struct bus *bus);
void cpu_reset(struct cpu *c);
/* Executes one instruction (or takes a pending interrupt). Returns the number
 * of cycles charged. */
int cpu_step(struct cpu *c);
/* Runs until `cycles` have elapsed or the CPU stops. Returns cycles run. */
uint64_t cpu_run(struct cpu *c, uint64_t cycles);
void cpu_raise_exception(struct cpu *c, enum exc e, uint32_t return_pc);
const char *cpu_cond_name(int cond);
void cpu_dump(struct cpu *c);
void cpu_add_hook(struct cpu *c, uint32_t addr, cpu_hook_fn fn, void *ctx);
void cpu_probe(struct cpu *c, enum probe_kind kind, uint8_t exc, uint32_t addr, uint32_t value);
void cpu_remove_hook(struct cpu *c, uint32_t addr);
/* convenience for hooks: return to the caller with a result */
void cpu_hook_return(struct cpu *c, uint32_t r12);
