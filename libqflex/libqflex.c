#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/tcg-cpu-ops.h"
#include "qemu/typedefs.h"
#include "sysemu/cpu-timers.h"
#include "include/qemu/seqlock.h"
#include "softmmu/timers-state.h"
#include "accel/tcg/tcg-accel-ops-icount.h"
#include "qemu/log.h"
#include "qapi/qapi-commands-misc.h"
#include "qapi/qapi-commands-control.h"
#include "sysemu/runstate.h"
#include "include/disas/disas.h"
#include "include/migration/snapshot.h"

#include "libqflex.h"
#include "libqflex-module.h"
#include "libqflex-legacy-api.h"

#include "qemu/plugin-pf.h"

#include "cpu.h"
#include "internals.h"

#include "target/arm/cpregs.h" // Need to be last
// ─────────────────────────────────────────────────────────────────────────────

vCPU_t* libqflex_vcpus = NULL;

// ─────────────────────────────────────────────────────────────────────────────

/**
 * Assert that register index are in range before retrieval
 * @param idx Index to be accessed
 * @param min Lower register range
 * @param max Upper register range
 *
 */
static inline void
assert_index_in_range(size_t idx, size_t min, size_t max) {
    g_assert(min <= idx && idx <= max);
}

/**
 * Assert that we are always looking for a core
 * that is actually emulated by QEMU.
 * @param idx A CPU/core index to access
 */
static inline vCPU_t*
lookup_vcpu(size_t idx)
{
    assert_index_in_range(idx, 0, qemu_libqflex_state.n_vcpus);
    return &libqflex_vcpus[idx];
}

/**
 * Retrieve pointer to CPU State and CPU Arch State from the global memory.
 * This avoid to retrieve and loop over cpu for every register access.
 *
 * Bryan Perdrizat
 *      Here we prefer accessing vCPU though their index for simplicity,
 *      despite that there exists other access method, like CPU_FOREACH(),
 *      and that it rely on the -smp parsing which may set thread/socket instead
 *      of cpus.
 *
 * @param n_vcpu Number of vCPU to retrieve.
 */
void
libqflex_populate_vcpus(size_t n_vcpu)
{
    //! DON'T FORGET TO FREE THE ARRAY ALLOCATION
    //! NOT THE CPU ITSELF
    libqflex_vcpus = g_new0(vCPU_t, n_vcpu);

    for(size_t i = 0; i < n_vcpu; i++)
    {
        libqflex_vcpus[i].index = i;

        libqflex_vcpus[i].state = qemu_get_cpu(i);
        g_assert(libqflex_vcpus[i].state != NULL);

        libqflex_vcpus[i].cc = CPU_GET_CLASS(libqflex_vcpus[i].state);
        g_assert(libqflex_vcpus[i].cc != NULL);

        libqflex_vcpus[i].env = libqflex_vcpus[i].state->env_ptr;
        g_assert(libqflex_vcpus[i].env != NULL);

        libqflex_vcpus[i].cpu = ARM_CPU(libqflex_vcpus[i].state);
        g_assert(libqflex_vcpus[i].cpu != NULL);
    }

    qemu_log("> [Libqflex] Populated %zu cpu(s)\n", n_vcpu);
}

uint64_t
libqflex_read_register(size_t cpu_index, register_type_t reg_type, size_t idx)
{

    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);

    switch (reg_type)
    {

    case GENERAL:
        assert_index_in_range(idx, 0, 31);
        return cpu_wrapper->env->xregs[idx];

    /**
     * aa32_vfp_dreg:
     * Return a pointer to the Dn register within env in 32-bit mode.
     */
    case FLOATING_POINT:
        /** Define a maximum sized vector register.
        * For 32-bit, this is a 128-bit NEON/AdvSIMD register.
        * For 64-bit, this is a 2048-bit SVE register.
        *
        * Note that the mapping between S, D, and Q views of the register bank
        * differs between AArch64 and AArch32.
        * In AArch32:
        *  Qn = regs[n].d[1]:regs[n].d[0]
        *  Dn = regs[n / 2].d[n & 1]
        *  Sn = regs[n / 4].d[n % 4 / 2],
        *       bits 31..0 for even n, and bits 63..32 for odd n
        *       (and regs[16] to regs[31] are inaccessible)
        * In AArch64:
        *  Zn = regs[n].d[*]
        *  Qn = regs[n].d[1]:regs[n].d[0]
        *  Dn = regs[n].d[0]
        *  Sn = regs[n].d[0] bits 31..0
        *  Hn = regs[n].d[0] bits 15..0
        *
        * This corresponds to the architecturally defined mapping between
        * the two execution states, and means we do not need to explicitly
        * map these registers when changing states.
        *
        * Align the data for use with TCG host vector operations.
        */
        assert_index_in_range(idx, 0, 63);
        return cpu_wrapper->env->vfp.zregs[idx].d[0];
        break;

    case PC:
        return cpu_wrapper->env->pc;

    case PSTATE:
        return pstate_read(cpu_wrapper->env);

    case SCTLR:
        assert_index_in_range(idx, 1, 3);
        return cpu_wrapper->env->cp15.sctlr_el[idx];
        break;

    case TPIDR:
        assert_index_in_range(idx, 0, 3);
        return cpu_wrapper->env->cp15.tpidr_el[idx];

    case TTBR0:
        assert_index_in_range(idx, 1, 3);
        return cpu_wrapper->env->cp15.ttbr0_el[idx];

    case TTBR1:
        assert_index_in_range(idx, 1, 2);
        return cpu_wrapper->env->cp15.ttbr1_el[idx];

    case TCR:
        assert_index_in_range(idx, 1, 3);
        return cpu_wrapper->env->cp15.tcr_el[idx];

    case ID_AA64MMFR0:
        return cpu_wrapper->cpu->isar.id_aa64mmfr0;
        break;

    case DAIF:
        return cpu_wrapper->env->daif;
        break;

    default:
        g_assert_not_reached();
    };

}


uint64_t
libqflex_read_sysreg(size_t cpu_index, uint8_t op0, uint8_t op1, uint8_t op2, uint8_t crn, uint8_t crm, bool ignore_permission_check)
{
    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);

    ARMCPRegInfo const * ri = get_arm_cp_reginfo(
        cpu_wrapper->cpu->cp_regs,
        ENCODE_AA64_CP_REG(CP_REG_ARM64_SYSREG_CP, crn, crm, op0, op1, op2));

    if (!ri) {
        // Unknown register; this might be a guest error or a QEMU
        // unimplemented feature.
        qemu_log("ERROR: read access to unsupported AArch64 "
                      "system register op0:%d op1:%d crn:%d crm:%d op2:%d\n",
                      op0, op1, crn, crm, op2);
        g_assert_not_reached();
    }
    // Check access permissions
    if (!ignore_permission_check && !cp_access_ok(arm_current_el(cpu_wrapper->env), ri, true)) {
        qemu_log("ERROR: access to sysreg with wrong permissions");
        g_assert_not_reached();
    }

    if (ri && !(ri->type & ARM_CP_NO_RAW))
    {
        return read_raw_cp_reg(cpu_wrapper->env, ri);
    }

    if (ri && (strcmp(ri->name, "SPSel") == 0))
    {
        return ri->readfn(cpu_wrapper->env, ri);
    }

    if (ri && (strcmp(ri->name, "DCZID_EL0") == 0))
    {
        return ri->readfn(cpu_wrapper->env, ri);
    }

    // Msutherl: do it the slow way by linear searching if previous encoding didn't work
    for (size_t i = 0; i < cpu_wrapper->cpu->cpreg_array_len; i++)
    {

        uint32_t regidx = kvm_to_cpreg_id(cpu_wrapper->cpu->cpreg_indexes[i]);

        ri = get_arm_cp_reginfo(cpu_wrapper->cpu->cp_regs, regidx);

        if (ri->opc0 == op0 &&
            ri->opc1 == op1 &&
            ri->opc2 == op2 &&
            ri->crn == crn &&
            ri->crm == crm &&
            !(ri->type & ARM_CP_NO_RAW)) {

            return read_raw_cp_reg(cpu_wrapper->env, ri);
        }
    }

    qemu_log("ERROR: QEMU did not recognize sysreg case");
    g_assert_not_reached();
    return 0;
}

size_t
libqflex_get_nb_cores(void)
{
    return qemu_libqflex_state.n_vcpus;
}

bool
libqflex_is_core_busy(size_t cpu_index)
{
    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);
    return !cpu_wrapper->state->halted;
}

bool libqflex_save_chpt_request(const char *snapshot_name){
    Error *err = NULL;
    bool result = save_snapshot(snapshot_name, true, NULL, false, NULL, SNAPSHOT_FORMAT_EXTERNAL_INCREMENTAL_DELTA, &err);
    if (result) {
        return true;
    } else {
        error_report_err(err);
        return false;
    }
}

void libqflex_notify_save_statistics(const char *file_name) {
    if (pf_save_statistics_cb) {
        pf_save_statistics_cb(file_name);
    }
}

physical_address_t
libqflex_translate_va2pa(size_t cpu_index, logical_address_t va, bool unprivileged)
{
    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);

    ARMMMUIdx mmu_idx = arm_mmu_idx(cpu_wrapper->env);
    if (unprivileged) {
        switch (mmu_idx) {
            case ARMMMUIdx_E10_0:
                break;
            case ARMMMUIdx_E10_1:
            case ARMMMUIdx_E10_1_PAN:
                mmu_idx = ARMMMUIdx_E10_0;
                break;
            case ARMMMUIdx_E20_2:
            case ARMMMUIdx_E20_2_PAN:
                mmu_idx = ARMMMUIdx_E20_0;
                break;
            default: {
                // Output the input MMU index.
                qemu_log("ERROR: Unpexted MMU index for unprivileged translation: %d\n", mmu_idx);
                g_assert_not_reached();
            }
        }
    }


    GetPhysAddrResult res = {};
    ARMMMUFaultInfo fi = {};

    int ret = get_phys_addr(cpu_wrapper->env, va, MMU_DATA_LOAD,
                        mmu_idx, &res, &fi);

    if (ret) {
        return -1;
    }
    return res.f.phys_addr;
}

logical_address_t
libqflex_get_pc(size_t cpu_index)
{
    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);
    return cpu_wrapper->env->pc;
}

bool
libqflex_has_interrupt(size_t cpu_index)
{

    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);
    return cpu_wrapper
        ->cc
        ->tcg_ops
            ->cpu_check_interrupt(
                cpu_wrapper->state,
                cpu_wrapper->state->interrupt_request);
}


void
libqflex_tick(void)
{
    g_assert(qemu_libqflex_state.is_configured);
    g_assert(qemu_libqflex_state.is_running);
    g_assert(qemu_libqflex_state.mode == MODE_TIMING);

    // proceed one clock cycle
    seqlock_write_lock(&timers_state.vm_clock_seqlock, &timers_state.vm_clock_lock);
    qatomic_set_i64(&timers_state.qemu_icount, timers_state.qemu_icount + 1);
    seqlock_write_unlock(&timers_state.vm_clock_seqlock, &timers_state.vm_clock_lock);
    // fire qemu timers to generate guest timer interrupts
    icount_account_warp_timer();
    icount_handle_deadline();

}

uint64_t
libqflex_advance(size_t cpu_index, bool trigger_count)
{
    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);

    return libqflex_step(cpu_wrapper->state);
}

/**
 * Fast-forward a vCPU through privileged (EL != 0) code until it returns to
 * user space (EL0), without involving the timing model.
 *
 * This does not advance virtual time: the kernel is executed in zero cycles.
 *
 * @param cpu_index   vCPU to advance.
 * @param yield_limit Return once this many WFE/YIELD hints (EXCP_YIELD) were
 *                    executed during this call, so that other vCPUs (e.g. the
 *                    lock holder) can make progress. 0 disables the limit.
 * @param insn_warn   Print a warning every time this many instructions were
 *                    executed during this call. Execution continues.
 *                    0 disables the warning.
 * @param executed    If non-NULL, receives the number of steps that
 *                    executed during this call.
 *
 * @return 0 if the vCPU is at EL0 (possibly without executing anything),
 *         EXCP_HALTED if the vCPU halted (WFI),
 *         EXCP_YIELD if the yield limit was reached,
 *         QEMU_EXCP_KERNEL_QUANTUM after 4096 steps (including plain spins),
 *         EXCP_QFLEX_* if the vCPU could not run.
 */
uint64_t
libqflex_run_until_el0(size_t cpu_index, uint64_t yield_limit,
                       uint64_t insn_warn, uint64_t *executed)
{
    vCPU_t *cpu_wrapper = lookup_vcpu(cpu_index);
    uint64_t steps  = 0;
    uint64_t yields = 0;
    uint64_t r      = 0;

    while (arm_current_el(cpu_wrapper->env) != 0) {
        r = libqflex_step(cpu_wrapper->state);

        if (r == EXCP_QFLEX_IDLE || r == EXCP_QFLEX_STOP ||
            r == EXCP_QFLEX_UNPLUG || r == EXCP_QFLEX_UNKNOWN) {
            // Nothing was executed, let Flexus decide what to do.
            break;
        }

        steps++;

        if (r == EXCP_HALTED) {
            break;
        }

        if (insn_warn && (steps % insn_warn) == 0) {
            qemu_log("> [Libqflex] WARNING: vCPU %zu executed %" PRIu64
                     " privileged instructions without returning to EL0 "
                     "(PC=0x%" PRIx64 ", EL=%d, yields=%" PRIu64 ")\n",
                     cpu_index, steps, (uint64_t)cpu_wrapper->env->pc,
                     arm_current_el(cpu_wrapper->env), yields);
        }

        if (r == EXCP_YIELD) {
            yields++;
            if (yield_limit && yields >= yield_limit) {
                break;
            }
        }

        // Bound every call, including spin loops with no WFE/YIELD hints.
        // The timing scheduler can run another vCPU at the same timestamp.
        if (steps >= 4096 && arm_current_el(cpu_wrapper->env) != 0) {
            r = QEMU_EXCP_KERNEL_QUANTUM;
            break;
        }

        r = 0;
    }

    if (executed) {
        *executed = steps;
    }

    return r;
}

char* libqflex_disas(size_t cpu_index, uint64_t addr, size_t size)
{
    vCPU_t* cpu_wrapper = lookup_vcpu(cpu_index);
    return plugin_disas(cpu_wrapper->state, addr, size);
}

void
libqflex_stop(char const * const msg)
{
    Error* err = NULL;
    qemu_log("> [Libqflex] Stopping: %s\n", msg);

    qmp_stop(&err);

    qemu_libqflex_state.is_running = false;
    qmp_quit(&err);
}

void
libqflex_read_main_memory(uint8_t* buffer, physical_address_t pa, size_t bytes)
{

    assert_index_in_range(bytes, 1, 16);

    if ((int64_t)(pa) < 0) {
        memset(buffer, -1, bytes);
        return;
    }

    cpu_physical_memory_read(pa, buffer, bytes);
}

void
libqflex_save_ckpt(char const * const dirname)
{
    int saved_vm_running = runstate_is_running();
    vm_stop(RUN_STATE_SAVE_VM);

    g_mkdir_with_parents(dirname, 0700);
    flexus_api.qmp(QMP_FLEXUS_DOSAVE, dirname);

    if (saved_vm_running)
        vm_start();
}

void
libqflex_load_ckpt(char const * const dirname)
{
    int saved_vm_running = runstate_is_running();
    vm_stop(RUN_STATE_SAVE_VM);

    flexus_api.qmp(QMP_FLEXUS_DOLOAD, dirname);

    if (saved_vm_running)
        vm_start();
}
