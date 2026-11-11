#!/usr/bin/env python3
"""Exercise the production fast-forward loop with a deterministic CPU stub.

Run with python3 timing-qemu/middleware/tests/test_kernel_quantum.py.
No guest image or QEMU build dependencies are required.
"""
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).parents[1] / "libqflex/libqflex.c").read_text()
start = source.index("uint64_t\nlibqflex_run_until_el0(")
end = source.index("\nchar* libqflex_disas", start)
loop = source[start:end]

preamble = r"""
#include <assert.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define EXCP_HALTED 0x10003
#define EXCP_YIELD 0x10004
#define EXCP_QFLEX_IDLE 0x10010
#define EXCP_QFLEX_UNPLUG 0x10011
#define EXCP_QFLEX_STOP 0x10012
#define EXCP_QFLEX_UNKNOWN 0x10013
#define QEMU_EXCP_KERNEL_QUANTUM 0x10014
#define qemu_log(...) fprintf(stderr, __VA_ARGS__)
typedef struct { uint64_t pc; int el; } Env;
typedef struct { Env *env; void *state; } vCPU_t;
static Env env;
static vCPU_t cpu = { &env, NULL };
static uint64_t calls, return_at, step_result;
static vCPU_t *lookup_vcpu(size_t index) { (void)index; return &cpu; }
static int arm_current_el(Env *e) { return e->el; }
static uint64_t libqflex_step(void *state) {
    (void)state;
    ++calls;
    if (return_at && calls == return_at) { env.el = 0; }
    return step_result;
}
static void reset(uint64_t result, uint64_t at) {
    calls = 0; return_at = at; step_result = result; env.el = 1;
}
"""

checks = r"""
int main(void) {
    uint64_t executed;
    // Ordinary syscall: stop as soon as EL0 is reached.
    reset(0, 17);
    assert(libqflex_run_until_el0(0, 1000, 0, &executed) == 0);
    assert(calls == 17 && executed == 17);
    // Plain spin, with hint limit disabled: still bounded.
    reset(0, 0);
    assert(libqflex_run_until_el0(0, 0, 0, &executed) == QEMU_EXCP_KERNEL_QUANTUM);
    assert(calls == 4096 && executed == 4096);
    // Return on the exact quantum boundary must count as EL0, not a yield.
    reset(0, 4096);
    assert(libqflex_run_until_el0(0, 0, 0, &executed) == 0);
    assert(executed == 4096);
    // WFE/YIELD remains an earlier exit.
    reset(EXCP_YIELD, 0);
    assert(libqflex_run_until_el0(0, 3, 0, &executed) == EXCP_YIELD);
    assert(executed == 3);
    // WFI returns immediately for the timed halt path.
    reset(EXCP_HALTED, 0);
    assert(libqflex_run_until_el0(0, 1000, 0, &executed) == EXCP_HALTED);
    assert(executed == 1);
    // No instruction executed when the CPU cannot run.
    reset(EXCP_QFLEX_IDLE, 0);
    assert(libqflex_run_until_el0(0, 1000, 0, &executed) == EXCP_QFLEX_IDLE);
    assert(executed == 0);
    // Already EL0: no functional step.
    reset(0, 0); env.el = 0;
    assert(libqflex_run_until_el0(0, 1000, 0, &executed) == 0);
    assert(executed == 0 && calls == 0);
    puts("kernel quantum tests passed");
}
"""

with tempfile.TemporaryDirectory(prefix="qflex-kernel-test-") as directory:
    test_source = Path(directory) / "test.c"
    binary = Path(directory) / "test"
    test_source.write_text(preamble + loop + checks)
    subprocess.run(
        ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(test_source), "-o", str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
