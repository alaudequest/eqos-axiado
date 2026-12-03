#include "eth_functions_utils.h"
#include "../CM7/baremetal/eqos_hw.h"
#include <stdio.h>

/* System time correction, EQOS databook 8.2.3 / 18.12.1 / 18.12.2.1 / 18.12.3:
 *   coarse correction = add / subtract an offset (MAC_System_Time_*_Update + TSUPDT): time jumps;
 *   fine correction   = change MAC_Timestamp_Addend (TSADDREG): time runs faster / slower, no jump.
 * Flow: 1_test_flow_markdown/TIMESTAMP_CORRECTION.md; test plan rows TS-01..TS-05 (test_cases.md).
 * eth_function_stm32.c includes this file; do not add it as a separate build source.
 * No packets: only the system time generator is tested.
 * Reference: CPU cycle counter (DWT->CYCCNT, SystemCoreClock). HCLK (clk_ptp_ref_i) and the CPU
 * clock come from the same PLL, so rates measured against it are exact even on the HSI: the
 * counting logic is tested, not the oscillator. Company chip: replace tcor_ref_cycles().
 * Setup (databook 18.12.1 steps 1-6): TSIE=0, TSENA=1, TSCTRLSSR=1 (ns rolls over at 1e9),
 *   SSINC = 10 ns, Addend A0 = 2^32 x 100 MHz / HCLK + TSADDREG, TSCFUPDT=1 (fine update),
 *   MAC_PPS_Control.TRGTMODSEL0 = 0 (target time only for the interrupt), then TSIE=1 (polling).
 * Cases, each adds one piece (first failure points to the broken part):
 *   1. TS-01 init:          TSINIT 100 s 0 ns                 -> 100 s .. 100 s + 1 ms, TSINIT clears
 *   2. TS-05 fine rate:     Addend A0 over 200 ms             -> 0 ppm +-50
 *   3. TS-03 coarse add:    +1.999999990 s (ns carry)         -> jump = offset +-2 us, TSUPDT clears
 *   4. TS-04 coarse sub:    -1.999999990 s (ns borrow),
 *                           TSS = 2^32 - s, TSSS = 1e9 - ns, ADDSUB = 1 -> jump = -offset +-2 us
 *   5. TS-04 coarse sub:    -3 s, TSSS = 1e9 (0x3B9ACA00)     -> jump = -3 s +-2 us
 *   6. TS-05 fine faster:   Addend A0 x (1 + 1000 ppm)        -> +1000 ppm +-50, no jump at TSADDREG
 *   7. TS-05 fine slower:   Addend A0 x (1 - 1000 ppm)        -> -1000 ppm +-50, no jump
 *   8. fine correction (databook 18.12.3): +1000 ppm until PPS0 target time = now + 500 ms,
 *      TSTRIG -> TSIS, TSTARGT0 = 1, TSTRGTERR0 = 0, TSTRIG clears; Addend back to A0
 *                                                             -> time gained 500 us +-25 us
 *   9. TS-02 coarse update: TSCFUPDT=0, SSINC/SNSINC from HCLK -> rate = SSINC/SNSINC read back
 *      x HCLK, +-50 ppm (STM32H755 has no SNSINC: about -10 % expected, still a PASS)
 * Registers restored at the end, also after a setup error. Returns the failure count,
 * -1 on setup error. */

#define TCOR_INIT_S             100U
#define TCOR_INIT_WINDOW_NS     1000000ULL      /* case 1: read within 1 ms after TSINIT */
#define TCOR_SSINC_NS           10U             /* fine update: 100 MHz tick */
#define TCOR_POLL_US            1000U           /* TSINIT / TSUPDT / TSADDREG self-clear timeout */
#define TCOR_RATE_WINDOW_MS     200U
#define TCOR_RATE_TOL_PPM       50
#define TCOR_JUMP_TOL_NS        2000
#define TCOR_SLEW_PPM           1000
#define TCOR_SLEW_TIME_NS       500000000ULL    /* case 8: fast addend until target = now + 500 ms */
#define TCOR_SLEW_TOL_NS        25000           /* 50 ppm x 500 ms */
#define TCOR_TRIG_TIMEOUT_NS    2000000000ULL
#define TCOR_NS_PER_S           1000000000ULL
#define TCOR_ABS(x)             ((x) < 0 ? -(x) : (x))

/* Registers / bits not defined in eqos_hw.h (EQoS databook names) */
#define TCOR_MAC_INT_STATUS     0x0b0u      /* MAC_Interrupt_Status */
#define TCOR_MAC_INT_ENABLE     0x0b4u      /* MAC_Interrupt_Enable */
#define TCOR_MAC_INT_TSIS       (1u << 12)  /* TSIS (status) / TSIE (enable) */
#define TCOR_TSC_TSUPDT         (1u << 3)   /* MAC_Timestamp_Control: add/subtract update, self-clears */
#define TCOR_TSC_TSTRIG         (1u << 4)   /* target time interrupt trigger, self-clears */
#define TCOR_SNSINC_SHIFT       8           /* MAC_Sub_Second_Increment.SNSINC [15:8] */
#define TCOR_MAC_SYS_TIME_SEC   0xb08u      /* MAC_System_Time_Seconds */
#define TCOR_MAC_SYS_TIME_NSEC  0xb0cu      /* MAC_System_Time_Nanoseconds */
#define TCOR_MAC_SYS_SEC_UPDATE 0xb10u      /* MAC_System_Time_Seconds_Update */
#define TCOR_MAC_SYS_NSEC_UPDATE 0xb14u     /* MAC_System_Time_Nanoseconds_Update */
#define TCOR_NSEC_UPDATE_ADDSUB (1u << 31)  /* 1 = subtract */
#define TCOR_MAC_TS_STATUS      0xb20u      /* MAC_Timestamp_Status (clear on read) */
#define TCOR_TSS_TSTARGT0       (1u << 1)
#define TCOR_TSS_TSTRGTERR0     (1u << 3)
#define TCOR_MAC_PPS_CONTROL    0xb70u      /* MAC_PPS_Control */
#define TCOR_PPS_TRGTMODSEL0_MASK (3u << 5) /* 0 = target time only for the interrupt */
#define TCOR_MAC_PPS0_TGT_SEC   0xb80u      /* MAC_PPS0_Target_Time_Seconds */
#define TCOR_MAC_PPS0_TGT_NSEC  0xb84u      /* MAC_PPS0_Target_Time_Nanoseconds */
#define TCOR_PPS0_TRGTBUSY0     (1u << 31)

static uint32_t tcor_addend0;               /* nominal addend: 10 ns per 10 ns */
static uint32_t tcor_cpu_hz;

/* Registers saved by tcor_save_regs(), written back by tcor_restore() */
static uint32_t tcor_tsc_saved, tcor_ssir_saved, tcor_addend_saved;
static uint32_t tcor_int_en_saved, tcor_pps_ctl_saved;

/* Set a self-clearing bit of a MAC register, poll until it clears (timeout_us). */
static bool tcor_set_and_poll(uint32_t offset, uint32_t bit, uint32_t timeout_us, const char *what)
{
    uint32_t elapsed = 0U;

    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, offset, AX_BASE_READ_REG32(EQOS_MAC_BASE, offset) | bit);
    while ((AX_BASE_READ_REG32(EQOS_MAC_BASE, offset) & bit) != 0U) {
        if (elapsed++ >= timeout_us) {
            printf("FAIL: %s did not clear\r\n", what);
            return false;
        }
        eqos_udelay(1U);
    }
    return true;
}

/* System time in ns (seconds re-read across a rollover). */
static uint64_t tcor_now_ns(void)
{
    uint32_t s = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_SYS_TIME_SEC);
    uint32_t ns = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_SYS_TIME_NSEC);

    if (AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_SYS_TIME_SEC) != s) {
        s = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_SYS_TIME_SEC);
        ns = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_SYS_TIME_NSEC);
    }
    return (uint64_t)s * TCOR_NS_PER_S + ns;
}

/* ---------- Reference clock (CPU cycle counter) ---------- */

static uint32_t tcor_ref_cycles(void)
{
    return DWT->CYCCNT;
}

/* Reference time between two cycle counts (< 2^32 cycles, about 8 s at 480 MHz). */
static uint64_t tcor_ref_ns(uint32_t cyc0, uint32_t cyc1)
{
    return (uint64_t)(uint32_t)(cyc1 - cyc0) * TCOR_NS_PER_S / tcor_cpu_hz;
}

/* One sample: cycle count and system time, read back to back. */
static void tcor_sample(uint64_t *sys_ns, uint32_t *cyc)
{
    *cyc = tcor_ref_cycles();
    *sys_ns = tcor_now_ns();
}

/* System time gained against the reference between two samples (negative = lost). */
static int64_t tcor_gain_ns(uint64_t sys0, uint32_t cyc0, uint64_t sys1, uint32_t cyc1)
{
    return (int64_t)(sys1 - sys0) - (int64_t)tcor_ref_ns(cyc0, cyc1);
}

/* System time rate against the reference over TCOR_RATE_WINDOW_MS, in ppm. */
static int32_t tcor_rate_ppm(void)
{
    const uint32_t window_cyc = tcor_cpu_hz / 1000U * TCOR_RATE_WINDOW_MS;
    uint64_t sys0, sys1;
    uint32_t cyc0, cyc1;

    tcor_sample(&sys0, &cyc0);
    while ((uint32_t)(tcor_ref_cycles() - cyc0) < window_cyc);
    tcor_sample(&sys1, &cyc1);
    return (int32_t)(tcor_gain_ns(sys0, cyc0, sys1, cyc1) * 1000000 /
                     (int64_t)tcor_ref_ns(cyc0, cyc1));
}

/* ---------- Correction helpers ---------- */

/* Addend for a rate change of ppm against A0. */
static uint32_t tcor_addend_ppm(int32_t ppm)
{
    return (uint32_t)((int64_t)tcor_addend0 + (int64_t)tcor_addend0 * ppm / 1000000);
}

/* Fine correction step: load a new addend (no printf, used between samples). */
static bool tcor_load_addend(uint32_t addend)
{
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_ADDEND, addend);
    return tcor_set_and_poll(EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSADDREG, TCOR_POLL_US, "TSADDREG");
}

/* Coarse correction (databook 18.12.2.1) step 1: offset s.ns in the Update registers.
 * Subtract: TSS = 2^32 - s, TSSS = 1e9 - ns (ns = 0 gives 0x3B9ACA00), ADDSUB = 1. */
static bool tcor_write_offset(bool subtract, uint32_t s, uint32_t ns)
{
    const uint32_t tss = subtract ? (uint32_t)(0U - s) : s;
    const uint32_t tsss = subtract ? (((uint32_t)TCOR_NS_PER_S - ns) | TCOR_NSEC_UPDATE_ADDSUB) : ns;

    return ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_SYS_SEC_UPDATE, 0xFFFFFFFFU, tss) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_SYS_NSEC_UPDATE, 0xFFFFFFFFU, tsss);
}

/* ---------- Setup / restore ---------- */

static void tcor_save_regs(void)
{
    tcor_tsc_saved     = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL);
    tcor_ssir_saved    = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR);
    tcor_addend_saved  = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_ADDEND);
    tcor_int_en_saved  = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_INT_ENABLE);
    tcor_pps_ctl_saved = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_PPS_CONTROL);
}

/* Databook 18.12.1 steps 1-6 (fine update); steps 7-8 (TSINIT) are case 1. */
static bool tcor_setup(void)
{
    const uint32_t hclk = eth_csr_clock_hz();
    const uint64_t addend0 = ((TCOR_NS_PER_S / TCOR_SSINC_NS) << 32) / hclk;
    const uint32_t cyc0 = tcor_ref_cycles();

    tcor_cpu_hz = SystemCoreClock;
    printf("Timestamp: HCLK %lu Hz, CPU %lu Hz, SSINC %u ns, Addend A0 0x%08lX\r\n",
           (unsigned long)hclk, (unsigned long)tcor_cpu_hz, TCOR_SSINC_NS, (unsigned long)addend0);
    /* the +1000 ppm addend must stay below 2^32 (tick rate below HCLK) */
    if (addend0 + addend0 * TCOR_SLEW_PPM / 1000000U > 0xFFFFFFFFULL) {
        printf("FAIL: HCLK too low for a 100 MHz tick + %d ppm\r\n", TCOR_SLEW_PPM);
        return false;
    }
    if (tcor_ref_cycles() == cyc0) {
        printf("FAIL: DWT->CYCCNT not counting\r\n");
        return false;
    }
    tcor_addend0 = (uint32_t)addend0;
    return ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_INT_ENABLE, TCOR_MAC_INT_TSIS, 0U) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSCFUPDT,
                          EQOS_MAC_TSC_TSENA | EQOS_MAC_TSC_TSCTRLSSR) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR, 0xFFFFFFFFU,
                          TCOR_SSINC_NS << EQOS_MAC_SSIR_SSINC_SHIFT) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_ADDEND, 0xFFFFFFFFU, tcor_addend0) &&
           tcor_set_and_poll(EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSADDREG, TCOR_POLL_US, "TSADDREG") &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, 0U, EQOS_MAC_TSC_TSCFUPDT) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_PPS_CONTROL, TCOR_PPS_TRGTMODSEL0_MASK, 0U) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_INT_ENABLE, 0U, TCOR_MAC_INT_TSIS);
}

static void tcor_restore(void)
{
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, TCOR_MAC_INT_ENABLE, tcor_int_en_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, TCOR_MAC_PPS_CONTROL, tcor_pps_ctl_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR, tcor_ssir_saved);
    (void)tcor_load_addend(tcor_addend_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, tcor_tsc_saved);
}

/* Print the case result; 1 when passed (added to the pass count). */
static unsigned int tcor_result(bool pass)
{
    printf("RESULT: %s\r\n", pass ? "PASS" : "FAIL");
    return pass ? 1U : 0U;
}

/* ---------- Cases ---------- */

/* Case 1/9 TS-01: TSINIT loads 100 s 0 ns (databook 18.12.1 steps 7-8). */
static bool tcor_case_init(void)
{
    const uint64_t init_ns = (uint64_t)TCOR_INIT_S * TCOR_NS_PER_S;

    printf("\r\n--- Case 1/9 TS-01 init: TSINIT %u s 0 ns: expect 100 s .. 100 s + 1 ms ---\r\n",
           TCOR_INIT_S);
    const bool ok = ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_SYS_SEC_UPDATE, 0xFFFFFFFFU, TCOR_INIT_S) &&
                    ETH_REG_UPDATE(EQOS_MAC_BASE, TCOR_MAC_SYS_NSEC_UPDATE, 0xFFFFFFFFU, 0U) &&
                    tcor_set_and_poll(EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSINIT, TCOR_POLL_US, "TSINIT");
    const uint64_t now_ns = tcor_now_ns();
    const bool in_range = now_ns >= init_ns && now_ns <= init_ns + TCOR_INIT_WINDOW_NS;

    printf("  system time %lu s %lu ns: %s\r\n", (unsigned long)(now_ns / TCOR_NS_PER_S),
           (unsigned long)(now_ns % TCOR_NS_PER_S), in_range ? "OK" : "FAIL");
    return ok && in_range;
}

/* Cases 2, 6, 7 (TS-05): load Addend A0 x (1 + ppm). Time must not jump at TSADDREG
 * and must run at ppm against the reference. Addend A0 is loaded again at the end. */
static bool tcor_case_fine_rate(const char *title, int32_t ppm)
{
    const uint32_t addend = tcor_addend_ppm(ppm);
    uint64_t sys0, sys1;
    uint32_t cyc0, cyc1;

    printf("\r\n--- Case %s: Addend 0x%08lX: expect %ld ppm, no jump ---\r\n",
           title, (unsigned long)addend, (long)ppm);
    tcor_sample(&sys0, &cyc0);
    const bool load_ok = tcor_load_addend(addend);
    tcor_sample(&sys1, &cyc1);
    const int64_t step_ns = tcor_gain_ns(sys0, cyc0, sys1, cyc1);
    const int32_t rate_ppm = tcor_rate_ppm();
    const bool restore_ok = tcor_load_addend(tcor_addend0);
    const bool step_ok = TCOR_ABS(step_ns) <= TCOR_JUMP_TOL_NS;
    const bool rate_ok = TCOR_ABS(rate_ppm - ppm) <= TCOR_RATE_TOL_PPM;

    printf("  step at TSADDREG %ld ns (limit +-%d): %s\r\n", (long)step_ns, TCOR_JUMP_TOL_NS,
           step_ok ? "OK" : "FAIL");
    printf("  rate %ld ppm over %u ms (expect %ld +-%d): %s\r\n", (long)rate_ppm,
           TCOR_RATE_WINDOW_MS, (long)ppm, TCOR_RATE_TOL_PPM, rate_ok ? "OK" : "FAIL");
    return load_ok && restore_ok && step_ok && rate_ok;
}

/* Cases 3-5 (TS-03 / TS-04): coarse correction of +-s.ns with TSUPDT.
 * Jump = system time gained against the reference across TSUPDT. */
static bool tcor_case_coarse(const char *title, bool subtract, uint32_t s, uint32_t ns)
{
    const int64_t offset_ns = (int64_t)s * (int64_t)TCOR_NS_PER_S + ns;
    const int64_t expected_ns = subtract ? -offset_ns : offset_ns;
    uint64_t sys0, sys1;
    uint32_t cyc0, cyc1;

    printf("\r\n--- Case %s: expect jump %s%lu.%09lu s ---\r\n", title, subtract ? "-" : "+",
           (unsigned long)s, (unsigned long)ns);
    const bool write_ok = tcor_write_offset(subtract, s, ns);
    tcor_sample(&sys0, &cyc0);
    const bool upd_ok = tcor_set_and_poll(EQOS_MAC_TS_CONTROL, TCOR_TSC_TSUPDT, TCOR_POLL_US, "TSUPDT");
    tcor_sample(&sys1, &cyc1);
    const int64_t err_ns = tcor_gain_ns(sys0, cyc0, sys1, cyc1) - expected_ns;
    const bool jump_ok = TCOR_ABS(err_ns) <= TCOR_JUMP_TOL_NS;

    printf("  before %lu s %09lu ns, after %lu s %09lu ns, jump error %ld ns (limit +-%d): %s\r\n",
           (unsigned long)(sys0 / TCOR_NS_PER_S), (unsigned long)(sys0 % TCOR_NS_PER_S),
           (unsigned long)(sys1 / TCOR_NS_PER_S), (unsigned long)(sys1 % TCOR_NS_PER_S),
           (long)err_ns, TCOR_JUMP_TOL_NS, jump_ok ? "OK" : "FAIL");
    return write_ok && upd_ok && jump_ok;
}

/* Case 8/9: fine correction procedure (databook 18.12.3). Run +1000 ppm fast until the PPS0
 * target time (now + 500 ms) raises TSIS, then load A0 again: time gained = 1000 ppm x 500 ms. */
static bool tcor_case_fine_slew(void)
{
    const int64_t expected_ns = (int64_t)(TCOR_SLEW_TIME_NS / 1000000U) * TCOR_SLEW_PPM;
    uint64_t sys0, sys1;
    uint32_t cyc0, cyc1, int_status;

    printf("\r\n--- Case 8/9 fine correction: +%d ppm until target time (now + 500 ms): "
           "expect TSIS, gain %ld ns ---\r\n", TCOR_SLEW_PPM, (long)expected_ns);
    const bool not_busy = (AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_PPS0_TGT_NSEC) &
                           TCOR_PPS0_TRGTBUSY0) == 0U;
    (void)AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_TS_STATUS);    /* clear old TSTARGT0 / TSIS */

    /* steps 1-2: faster addend; steps 4-6: target time, TSIE (setup), TSTRIG */
    tcor_sample(&sys0, &cyc0);
    const bool fast_ok = tcor_load_addend(tcor_addend_ppm(TCOR_SLEW_PPM));
    const uint64_t target_ns = tcor_now_ns() + TCOR_SLEW_TIME_NS;
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, TCOR_MAC_PPS0_TGT_SEC, (uint32_t)(target_ns / TCOR_NS_PER_S));
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, TCOR_MAC_PPS0_TGT_NSEC, (uint32_t)(target_ns % TCOR_NS_PER_S));
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL,
                        AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL) | TCOR_TSC_TSTRIG);

    /* steps 3, 7: wait for TSIS (read before MAC_Timestamp_Status, which clears it) */
    do {
        int_status = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_INT_STATUS);
    } while ((int_status & TCOR_MAC_INT_TSIS) == 0U &&
             tcor_ref_ns(cyc0, tcor_ref_cycles()) < TCOR_TRIG_TIMEOUT_NS);

    /* step 8: addend back to A0 */
    const bool back_ok = tcor_load_addend(tcor_addend0);
    tcor_sample(&sys1, &cyc1);
    const uint32_t ts_status = AX_BASE_READ_REG32(EQOS_MAC_BASE, TCOR_MAC_TS_STATUS);
    const uint32_t tsc = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL);
    const bool tsis = (int_status & TCOR_MAC_INT_TSIS) != 0U;
    const bool status_ok = tsis && (ts_status & TCOR_TSS_TSTARGT0) != 0U &&
                           (ts_status & TCOR_TSS_TSTRGTERR0) == 0U && (tsc & TCOR_TSC_TSTRIG) == 0U;
    const int64_t gain_ns = tcor_gain_ns(sys0, cyc0, sys1, cyc1);
    const bool gain_ok = TCOR_ABS(gain_ns - expected_ns) <= TCOR_SLEW_TOL_NS;

    printf("  TRGTBUSY0 before %s, TSIS %u, MAC_Timestamp_Status 0x%08lX (TSTARGT0 %lu, "
           "TSTRGTERR0 %lu), TSTRIG %lu: %s\r\n", not_busy ? "0" : "1", tsis,
           (unsigned long)ts_status, (unsigned long)((ts_status & TCOR_TSS_TSTARGT0) != 0U),
           (unsigned long)((ts_status & TCOR_TSS_TSTRGTERR0) != 0U),
           (unsigned long)((tsc & TCOR_TSC_TSTRIG) != 0U), status_ok ? "OK" : "FAIL");
    printf("  time gained %ld ns (expect %ld +-%d): %s\r\n", (long)gain_ns, (long)expected_ns,
           TCOR_SLEW_TOL_NS, gain_ok ? "OK" : "FAIL");
    return not_busy && fast_ok && back_ok && status_ok && gain_ok;
}

/* Case 9/9 TS-02: coarse update mode (TSCFUPDT=0): SSINC.SNSINC ns added every HCLK cycle.
 * Expected rate from the read-back SSINC/SNSINC, so a missing SNSINC still passes. */
static bool tcor_case_coarse_update_rate(void)
{
    const uint32_t hclk = eth_csr_clock_hz();
    const uint32_t period_x256 = (uint32_t)((256ULL * TCOR_NS_PER_S + hclk / 2U) / hclk);

    printf("\r\n--- Case 9/9 TS-02 coarse update: TSCFUPDT=0, SSINC %lu, SNSINC %lu: "
           "expect rate from read-back ---\r\n", (unsigned long)(period_x256 >> 8),
           (unsigned long)(period_x256 & 0xFFU));
    const bool mode_ok = ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSCFUPDT, 0U);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR,
                        ((period_x256 >> 8) << EQOS_MAC_SSIR_SSINC_SHIFT) |
                        ((period_x256 & 0xFFU) << TCOR_SNSINC_SHIFT));
    const uint32_t ssir = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR);
    const uint32_t incr_x256 = (((ssir >> EQOS_MAC_SSIR_SSINC_SHIFT) & 0xFFU) << 8) |
                               ((ssir >> TCOR_SNSINC_SHIFT) & 0xFFU);
    /* system time per second = incr_x256 / 256 ns x HCLK; ppm = (that - 1e9) / 1000 */
    const int32_t expected_ppm =
        (int32_t)(((int64_t)incr_x256 * hclk / 256 - (int64_t)TCOR_NS_PER_S) / 1000);
    const int32_t rate_ppm = tcor_rate_ppm();
    const bool rate_ok = TCOR_ABS(rate_ppm - expected_ppm) <= TCOR_RATE_TOL_PPM;

    printf("  MAC_Sub_Second_Increment 0x%08lX, rate %ld ppm (expect %ld +-%d): %s\r\n",
           (unsigned long)ssir, (long)rate_ppm, (long)expected_ppm, TCOR_RATE_TOL_PPM,
           rate_ok ? "OK" : "FAIL");
    return mode_ok && rate_ok;
}

int eth_test_ts_correction(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                           struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    const unsigned int case_count = 9U;
    unsigned int passes = 0U;

    printf("\r\n ========== Begin system time correction test ==========\r\n");
    if (eth == NULL || tx_desc == NULL || rx_desc == NULL || rx_buf == NULL)
        return -1;

    tcor_save_regs();
    if (!tcor_setup()) {
        printf("RESULT: FAIL (setup)\r\n");
        tcor_restore();
        return -1;
    }

    passes += tcor_result(tcor_case_init());
    passes += tcor_result(tcor_case_fine_rate("2/9 TS-05 fine: Addend A0", 0));
    passes += tcor_result(tcor_case_coarse("3/9 TS-03 coarse add (ns carry)", false, 1U, 999999990U));
    passes += tcor_result(tcor_case_coarse("4/9 TS-04 coarse subtract (ns borrow)", true, 1U, 999999990U));
    passes += tcor_result(tcor_case_coarse("5/9 TS-04 coarse subtract, whole seconds", true, 3U, 0U));
    passes += tcor_result(tcor_case_fine_rate("6/9 TS-05 fine: faster", TCOR_SLEW_PPM));
    passes += tcor_result(tcor_case_fine_rate("7/9 TS-05 fine: slower", -TCOR_SLEW_PPM));
    passes += tcor_result(tcor_case_fine_slew());
    passes += tcor_result(tcor_case_coarse_update_rate());

    tcor_restore();
    printf("\r\n========== System time correction test: %u/%u PASS, %u failure(s) ==========\r\n",
           passes, case_count, case_count - passes);
    return (int)(case_count - passes);
}
