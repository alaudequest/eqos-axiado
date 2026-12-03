#include "eth_functions_utils.h"
#include "../CM7/baremetal/eqos_hw.h"
#include <stdio.h>
#include <string.h>

/* MAC PTP Offload (PTO), EQOS databook 8.7 / Table 8-11 / 18.13.
 * Flow: 1_test_flow_markdown/TIMESTAMP_PTP_OFFLOAD_flow.md (cases B2, B1, A1, B3 coded).
 * eth_function_stm32.c includes this file; do not add it as a separate build source.
 * eth_rmii_mac_lb() calls it after mac_start(): internal MAC loopback, 100 Mbps full duplex.
 * Setup: system time coarse update (SSINC/SNSINC from HCLK), start 100 s;
 *   MAC_Timestamp_Control TSENA, TSCTRLSSR, TSVER2ENA, TSIPENA (PTP over Ethernet), TSENALL=0;
 *   MAC_Interrupt_Enable.TSIE=1 (polling); MAC_Packet_Filter.PM=1;
 *   MAC_Source_Port_Identity0/1/2 = 0x44556677 / 0x00112233 / 0x0001; MAC_PTO_Control DN=0, PTOEN=1.
 * Cases, each adds one piece (first failure points to the broken part):
 *   1. B2  manager:     ASYNCEN=1, LSI=0x0F, ASYNCTRIG=1      -> 1 Sync (generation + TX timestamp)
 *   2. B1  manager:     ASYNCEN=1, LSI=0, wait 3.5 s          -> 3..4 Sync, interval 1 s +-10 %
 *   3. A1  subordinate: software sends Sync                   -> 1 Delay_Req (RX parser + response)
 *   4. B3  manager:     software sends Delay_Req              -> 1 Delay_Resp (receiveTimestamp,
 *                       requestingPortIdentity, sequenceId, logMessageInterval = DRSYNCR + LSI)
 * Each MAC-generated frame: RDES1 PFT=1, PV=1, PMT; DA 01:1B:19:00:00:00, messageType, versionPTP=2,
 * domainNumber=DN, twoStepFlag=0, sourcePortIdentity = MAC_Source_Port_Identity*; event messages:
 * originTimestamp between the system time before the case and at reception;
 * Delay_Req: TXTSSIS=1, TXTSSMIS=0, MAC_Tx_Timestamp_Status_* = originTimestamp.
 * One-step Sync: TXTSSIS not required (STM32H755 run: generated Sync sets no TXTSSIS);
 * if TXTSSIS=1 the register pair must still equal originTimestamp. No TX descriptor used.
 * PTP fields are big-endian on the wire: read with pto_be16/32(), written with pto_put_be16/32().
 * Registers restored at the end (PTOEN=0), also after a setup error.
 * Returns the failure count, -1 on setup error. */

#define PTO_EVENT_MSG_LEN       58U         /* 14 + 44 (Sync / Delay_Req), MAC pads to 60 */
#define PTO_RX_TIMEOUT_US       10000U
#define PTO_RX_WINDOW_NS        3000000000ULL   /* 3 s */
#define PTO_B1_WINDOW_NS        3500000000ULL   /* 3.5 s */
#define PTO_SYNC_INT_MIN_NS     900000000ULL    /* B1: 1 s - 10 % */
#define PTO_SYNC_INT_MAX_NS     1100000000ULL   /* B1: 1 s + 10 % */
#define PTO_SYS_TIME_START_S    100U
#define PTO_TS_POLL_US          1000U
#define PTO_MAX_MSGS            8U          /* originTimestamps kept per receive window */
#define PTO_DOMAIN_NUM          0U          /* MAC_PTO_Control.DN */

/* Frame layout: Ethernet header, then the PTP header (offsets from the PTP header start) */
#define PTO_OFS_ETHERTYPE       12U
#define PTO_ETHERTYPE_PTP       0x88F7U
#define PTO_PTP_OFS             14U         /* PTP header starts after the Ethernet header */
#define PTO_OFS_MSG_TYPE        0U          /* transportSpecific[7:4] | messageType[3:0] */
#define PTO_OFS_VERSION         1U          /* versionPTP[3:0] */
#define PTO_OFS_MSG_LEN         2U          /* messageLength, 2 bytes */
#define PTO_OFS_DOMAIN          4U          /* domainNumber */
#define PTO_OFS_FLAGS           6U          /* flagField octet 0 */
#define PTO_OFS_SRC_PORT_ID     20U         /* sourcePortIdentity, 10 bytes */
#define PTO_OFS_SEQ_ID          30U         /* sequenceId, 2 bytes */
#define PTO_OFS_CTRL            32U         /* controlField */
#define PTO_OFS_LOG_MSG_INT     33U         /* logMessageInterval */
#define PTO_OFS_TS              34U         /* origin/receiveTimestamp: 48-bit s + 32-bit ns */
#define PTO_OFS_REQ_PORT_ID     44U         /* Delay_Resp requestingPortIdentity, 10 bytes */
#define PTO_PORT_ID_LEN         10U
#define PTO_MSG_TYPE_MASK       0x0FU
#define PTO_FLAG_TWO_STEP       0x02U       /* flagField octet 0 bit 1 */
#define PTO_HDR_MIN_LEN         (PTO_PTP_OFS + PTO_OFS_TS)                          /* 48 */
#define PTO_RESP_MIN_LEN        (PTO_PTP_OFS + PTO_OFS_REQ_PORT_ID + PTO_PORT_ID_LEN) /* 68 */

/* PTP messageType and RDES1.PMT codes */
#define PTO_MSG_SYNC            0x0U
#define PTO_MSG_DELAY_REQ       0x1U
#define PTO_MSG_DELAY_RESP      0x9U
#define PTO_PMT_SYNC            1U
#define PTO_PMT_DELAY_REQ       3U
#define PTO_PMT_DELAY_RESP      4U

/* Registers / bits not defined in eqos_hw.h (EQoS databook names) */
#define PTO_MAC_INT_ENABLE      0x0b4u      /* MAC_Interrupt_Enable */
#define PTO_MAC_INT_TSIE        (1u << 12)
#define PTO_TSC_TSVER2ENA       (1u << 10)
#define PTO_TSC_TSIPENA         (1u << 11)
#define PTO_TSC_TSEVNTENA       (1u << 14)
#define PTO_TSC_TSMSTRENA       (1u << 15)
#define PTO_TSC_SNAPTYPSEL_MASK (3u << 16)
#define PTO_TSC_MODE_MASK       (PTO_TSC_SNAPTYPSEL_MASK | PTO_TSC_TSMSTRENA | PTO_TSC_TSEVNTENA)
#define PTO_TSC_SUBORDINATE     (PTO_TSC_TSEVNTENA)                       /* 00/0/1, flow mode A */
#define PTO_TSC_MANAGER         (PTO_TSC_TSMSTRENA | PTO_TSC_TSEVNTENA)   /* 00/1/1, flow mode B */
#define PTO_SNSINC_SHIFT        8           /* MAC_Sub_Second_Increment.SNSINC [15:8] */
#define PTO_MAC_SYS_TIME_SEC    0xb08u      /* MAC_System_Time_Seconds */
#define PTO_MAC_SYS_TIME_NSEC   0xb0cu      /* MAC_System_Time_Nanoseconds */
#define PTO_MAC_SYS_SEC_UPDATE  0xb10u      /* MAC_System_Time_Seconds_Update */
#define PTO_MAC_SYS_NSEC_UPDATE 0xb14u      /* MAC_System_Time_Nanoseconds_Update */
#define PTO_MAC_TS_STATUS       0xb20u      /* MAC_Timestamp_Status */
#define PTO_TSS_TXTSSIS         (1u << 15)
#define PTO_MAC_TXTS_NSEC       0xb30u      /* MAC_Tx_Timestamp_Status_Nanoseconds */
#define PTO_TXTS_TXTSSMIS       (1u << 31)
#define PTO_TXTS_NSEC_MASK      0x7FFFFFFFu
#define PTO_MAC_TXTS_SEC        0xb34u      /* MAC_Tx_Timestamp_Status_Seconds */
#define PTO_MAC_PTO_CONTROL     0xbc0u      /* MAC_PTO_Control */
#define PTO_CTL_PTOEN           (1u << 0)
#define PTO_CTL_ASYNCEN         (1u << 1)
#define PTO_CTL_ASYNCTRIG       (1u << 4)
#define PTO_CTL_DN_SHIFT        8
#define PTO_MAC_SRC_PORT_ID0    0xbc4u      /* MAC_Source_Port_Identity0 [31:0] */
#define PTO_MAC_SRC_PORT_ID1    0xbc8u      /* MAC_Source_Port_Identity1 [63:32] */
#define PTO_MAC_SRC_PORT_ID2    0xbccu      /* MAC_Source_Port_Identity2 [79:64] */
#define PTO_MAC_LOG_MSG_INT     0xbd0u      /* MAC_Log_Message_Interval */
#define PTO_LMI_LSI(x)          ((uint32_t)(x) << 0)
#define PTO_LMI_DRSYNCR(x)      ((uint32_t)(x) << 8)
#define PTO_DMA_CH0_CUR_TXDESC  0x144u      /* DMA_CH0_Current_App_TxDesc (from EQOS_DMA_BASE) */
#define PTO_RDES1_PMT(r)        (((r) >> 8) & 0xFu)
#define PTO_RDES1_PFT           (1u << 12)
#define PTO_RDES1_PV            (1u << 13)

static const uint8_t pto_ptp_da[6] = {0x01, 0x1B, 0x19, 0x00, 0x00, 0x00};
/* sourcePortIdentity of our software Sync / Delay_Req */
static const uint8_t pto_sw_port_id[PTO_PORT_ID_LEN] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
                                                        0x00, 0x01, 0x00, 0x01};
/* Expected sourcePortIdentity of MAC-generated messages: MAC_Source_Port_Identity2:1:0 */
static uint8_t pto_mac_port_id[PTO_PORT_ID_LEN];
static uint8_t pto_tx_frame[64] __attribute__((aligned(32)));
static uint8_t pto_rx_frame[EQOS_BUF_SIZE];

/* Registers saved by pto_save_regs(), written back by pto_restore() */
static uint32_t pto_tsc_saved, pto_ssir_saved, pto_ctl_saved;
static uint32_t pto_lmi_saved, pto_pfr_saved, pto_int_en_saved;

/* Big-endian (network order) field <-> CPU value. */
static uint16_t pto_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t pto_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void pto_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void pto_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Set a self-clearing bit of a MAC register, poll until it clears (timeout_us). */
static bool pto_set_and_poll(uint32_t offset, uint32_t bit, uint32_t timeout_us, const char *what)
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

/* System time, coarse update (MAC_ISR_TSIS_flow.md Setup 1-3): one tick per HCLK cycle,
 * SSINC = integer ns, SNSINC = fraction x 256; start PTO_SYS_TIME_START_S s 0 ns. */
static bool pto_ts_init(void)
{
    const uint32_t hclk = eth_csr_clock_hz();
    const uint32_t period_x256 = (uint32_t)((256000000000ULL + hclk / 2U) / hclk);
    const uint32_t ssir = ((period_x256 >> 8) << EQOS_MAC_SSIR_SSINC_SHIFT) |
                          ((period_x256 & 0xFFU) << PTO_SNSINC_SHIFT);

    printf("Timestamp: HCLK %lu Hz, SSINC %lu, SNSINC %lu\r\n", (unsigned long)hclk,
           (unsigned long)(period_x256 >> 8), (unsigned long)(period_x256 & 0xFFU));
    if (!ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSCFUPDT,
                        EQOS_MAC_TSC_TSENA | EQOS_MAC_TSC_TSCTRLSSR))
        return false;
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR, ssir);
    if (AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR) != ssir)
        printf("NOTE: MAC_Sub_Second_Increment reads 0x%08lX (no SNSINC?), time rate off\r\n",
               (unsigned long)AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR));
    return ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_SYS_SEC_UPDATE, 0xFFFFFFFFU, PTO_SYS_TIME_START_S) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_SYS_NSEC_UPDATE, 0xFFFFFFFFU, 0U) &&
           pto_set_and_poll(EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSINIT, PTO_TS_POLL_US, "TSINIT");
}

/* System time in ns (seconds re-read across a rollover). */
static uint64_t pto_now_ns(void)
{
    uint32_t s = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SYS_TIME_SEC);
    uint32_t ns = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SYS_TIME_NSEC);

    if (AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SYS_TIME_SEC) != s) {
        s = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SYS_TIME_SEC);
        ns = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SYS_TIME_NSEC);
    }
    return (uint64_t)s * 1000000000ULL + ns;
}

/* DMA_CH0_Current_App_TxDesc: must not move, the MAC sends its messages without a descriptor. */
static uint32_t pto_cur_txdesc(void)
{
    return AX_BASE_READ_REG32(EQOS_DMA_BASE, PTO_DMA_CH0_CUR_TXDESC);
}

static bool pto_txdesc_unchanged(uint32_t txdesc_before)
{
    return pto_cur_txdesc() == txdesc_before;
}

/* Stop the offload, drain RX, clear old TX timestamp / status, then program the mode
 * (MAC_Timestamp_Control), MAC_Log_Message_Interval and MAC_PTO_Control (PTOEN=1 added). */
static bool pto_set_mode(uint32_t tsc_mode, uint32_t pto_ctl, uint32_t lmi)
{
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL, 0U);
    while (eth_ingress_packet(0, pto_rx_frame, sizeof(pto_rx_frame)) != ETH_PKT_ETIMEOUT);
    /* clear-on-read status registers */
    (void)AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_TXTS_NSEC);
    (void)AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_TXTS_SEC);
    (void)AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_TS_STATUS);
    return ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, PTO_TSC_MODE_MASK, tsc_mode) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_LOG_MSG_INT, 0xFFFFFFFFU, lmi) &&
           ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL, 0xFFFFFFFFU,
                          (PTO_DOMAIN_NUM << PTO_CTL_DN_SHIFT) | PTO_CTL_PTOEN | pto_ctl);
}

/* Software PTP event message (Sync / Delay_Req), 58 bytes: DA PTP multicast, SA src_mac,
 * EtherType 0x88F7, PTPv2 header, domain 0, twoStepFlag 0, sourcePortIdentity pto_sw_port_id. */
static void pto_build_event_msg(const uint8_t *src_mac, uint8_t msg, uint16_t seq)
{
    uint8_t *p = pto_tx_frame + PTO_PTP_OFS;

    memset(pto_tx_frame, 0, sizeof(pto_tx_frame));
    memcpy(pto_tx_frame, pto_ptp_da, 6U);
    memcpy(pto_tx_frame + 6U, src_mac, 6U);
    pto_put_be16(pto_tx_frame + PTO_OFS_ETHERTYPE, PTO_ETHERTYPE_PTP);
    p[PTO_OFS_MSG_TYPE] = msg;                      /* transportSpecific 0 | messageType */
    p[PTO_OFS_VERSION] = 0x02U;                     /* versionPTP 2 */
    pto_put_be16(p + PTO_OFS_MSG_LEN, PTO_EVENT_MSG_LEN - PTO_PTP_OFS);   /* 44 */
    memcpy(p + PTO_OFS_SRC_PORT_ID, pto_sw_port_id, PTO_PORT_ID_LEN);
    pto_put_be16(p + PTO_OFS_SEQ_ID, seq);
    p[PTO_OFS_CTRL] = (msg == PTO_MSG_SYNC) ? 0x00U : 0x01U;
    p[PTO_OFS_LOG_MSG_INT] = (msg == PTO_MSG_SYNC) ? 0x00U : 0x7FU;
}

/* Next received frame before end_ns: length, or -1 when the window is over. */
static int pto_rx_until(uint64_t end_ns)
{
    while (pto_now_ns() < end_ns) {
        const int len = eth_ingress_packet(0, pto_rx_frame, sizeof(pto_rx_frame));
        if (len >= 0)
            return len;
    }
    return -1;
}

/* messageType of the received frame */
static unsigned int pto_rx_msg_type(void)
{
    return pto_rx_frame[PTO_PTP_OFS + PTO_OFS_MSG_TYPE] & PTO_MSG_TYPE_MASK;
}

/* True when the received frame is a PTP message with sourcePortIdentity = MAC's. */
static bool pto_is_mac_generated(int len)
{
    return len >= (int)PTO_HDR_MIN_LEN &&
           pto_be16(pto_rx_frame + PTO_OFS_ETHERTYPE) == PTO_ETHERTYPE_PTP &&
           memcmp(pto_rx_frame + PTO_PTP_OFS + PTO_OFS_SRC_PORT_ID, pto_mac_port_id,
                  PTO_PORT_ID_LEN) == 0;
}

/* Header checks of a MAC-generated message (pto_is_mac_generated() already true). */
static bool pto_check_gen_header(uint8_t msg, uint32_t pmt)
{
    const uint8_t *p = pto_rx_frame + PTO_PTP_OFS;
    const uint32_t rdes1 = eth_pkt_last_rx(0)->rdes1;
    const bool ok = memcmp(pto_rx_frame, pto_ptp_da, 6U) == 0 &&
                    pto_rx_msg_type() == msg && (p[PTO_OFS_MSG_TYPE] >> 4) == 0U &&
                    (p[PTO_OFS_VERSION] & 0x0FU) == 2U &&
                    p[PTO_OFS_DOMAIN] == PTO_DOMAIN_NUM &&
                    (p[PTO_OFS_FLAGS] & PTO_FLAG_TWO_STEP) == 0U &&
                    (rdes1 & PTO_RDES1_PFT) != 0U && (rdes1 & PTO_RDES1_PV) != 0U &&
                    PTO_RDES1_PMT(rdes1) == pmt;

    printf("  msg %u seq %u DA %02X:%02X:%02X:%02X:%02X:%02X dom %u flags %02X%02X "
           "RDES1 0x%08lX (PMT %lu): %s\r\n", pto_rx_msg_type(),
           (unsigned)pto_be16(p + PTO_OFS_SEQ_ID),
           pto_rx_frame[0], pto_rx_frame[1], pto_rx_frame[2], pto_rx_frame[3], pto_rx_frame[4],
           pto_rx_frame[5], p[PTO_OFS_DOMAIN], p[PTO_OFS_FLAGS], p[PTO_OFS_FLAGS + 1U],
           (unsigned long)rdes1, (unsigned long)PTO_RDES1_PMT(rdes1), ok ? "OK" : "FAIL");
    return ok;
}

/* Generated event message: originTimestamp in [t_start_ns, system time now]. TXTSSIS=1 required
 * when need_txtssis (Delay_Req); when TXTSSIS=1: TXTSSMIS=0, MAC_Tx_Timestamp_Status_* =
 * originTimestamp. *origin_total_ns = originTimestamp (ns). */
static bool pto_check_origin_ts(uint64_t t_start_ns, bool need_txtssis, uint64_t *origin_total_ns)
{
    const uint64_t t_now_ns = pto_now_ns();
    const uint8_t *ts_field = pto_rx_frame + PTO_PTP_OFS + PTO_OFS_TS;
    const uint32_t ts_status = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_TS_STATUS);
    const uint32_t tx_ns_reg = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_TXTS_NSEC);
    const uint32_t tx_s = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_TXTS_SEC);
    const uint32_t tx_ns = tx_ns_reg & PTO_TXTS_NSEC_MASK;
    /* 48-bit seconds: bytes 0-1 = [47:32] (must be 0), bytes 2-5 = [31:0]; bytes 6-9 = ns */
    const uint32_t origin_s = pto_be32(ts_field + 2);
    const uint32_t origin_ns = pto_be32(ts_field + 6);
    const uint64_t origin = (uint64_t)origin_s * 1000000000ULL + origin_ns;
    const bool txtssis = (ts_status & PTO_TSS_TXTSSIS) != 0U;
    const bool in_range = pto_be16(ts_field) == 0U && origin >= t_start_ns && origin <= t_now_ns;
    const bool reg_ok = (tx_ns_reg & PTO_TXTS_TXTSSMIS) == 0U && tx_s == origin_s &&
                        tx_ns == origin_ns;
    const bool ok = in_range && (txtssis ? reg_ok : !need_txtssis);

    printf("  originTimestamp %lu s %lu ns, window %lu..%lu us: %s\r\n",
           (unsigned long)origin_s, (unsigned long)origin_ns, (unsigned long)(t_start_ns / 1000U),
           (unsigned long)(t_now_ns / 1000U), in_range ? "OK" : "FAIL");
    printf("  TXTSSIS %lu (%s), Tx_Timestamp %lu s %lu ns (TXTSSMIS %lu)%s: %s\r\n",
           (unsigned long)txtssis, need_txtssis ? "required" : "not required",
           (unsigned long)tx_s, (unsigned long)tx_ns, (unsigned long)(tx_ns_reg >> 31),
           txtssis ? (reg_ok ? ", = originTimestamp" : ", != originTimestamp") : "",
           ok ? "OK" : "FAIL");
    *origin_total_ns = origin;
    return ok;
}

/* Collect MAC-generated event messages (Sync / Delay_Req) of type msg for window_ns.
 * Each is checked (header, then originTimestamp >= t_start_ns, TXTSSIS when need_txtssis);
 * other frames are logged. Returns the count, *all_ok = every one passed,
 * origin_ns[] = originTimestamps (first PTO_MAX_MSGS). */
static unsigned int pto_collect(uint8_t msg, bool need_txtssis, uint64_t t_start_ns,
                                uint64_t window_ns, uint64_t origin_ns[], bool *all_ok)
{
    const uint32_t pmt = (msg == PTO_MSG_SYNC) ? PTO_PMT_SYNC : PTO_PMT_DELAY_REQ;
    const uint64_t end_ns = pto_now_ns() + window_ns;
    unsigned int msg_count = 0U;
    uint64_t origin = 0U;
    int len;

    *all_ok = true;
    while ((len = pto_rx_until(end_ns)) >= 0) {
        if (!pto_is_mac_generated(len) || pto_rx_msg_type() != msg) {
            printf("  (other frame: len %d, type %04X, msg %u, PMT %lu)\r\n", len,
                   (unsigned)pto_be16(pto_rx_frame + PTO_OFS_ETHERTYPE), pto_rx_msg_type(),
                   (unsigned long)PTO_RDES1_PMT(eth_pkt_last_rx(0)->rdes1));
            continue;
        }
        bool ok = pto_check_gen_header(msg, pmt);
        ok = pto_check_origin_ts(t_start_ns, need_txtssis, &origin) && ok;
        if (msg_count < PTO_MAX_MSGS)
            origin_ns[msg_count] = origin;
        *all_ok = *all_ok && ok;
        ++msg_count;
    }
    return msg_count;
}

/* ---------- Setup / restore ---------- */

static void pto_save_regs(void)
{
    pto_tsc_saved    = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL);
    pto_ssir_saved   = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR);
    pto_ctl_saved    = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL);
    pto_lmi_saved    = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_LOG_MSG_INT);
    pto_pfr_saved    = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER);
    pto_int_en_saved = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_INT_ENABLE);
}

/* System time, timestamp control, TSIE, PM, MAC_Source_Port_Identity*; builds pto_mac_port_id. */
static bool pto_setup(void)
{
    if (!pto_ts_init() ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, EQOS_MAC_TSC_TSENALL,
                        PTO_TSC_TSVER2ENA | PTO_TSC_TSIPENA) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_INT_ENABLE, 0U, PTO_MAC_INT_TSIE) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, 0U, EQOS_MAC_PKT_FILTER_PM) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_SRC_PORT_ID0, 0xFFFFFFFFU, 0x44556677U) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_SRC_PORT_ID1, 0xFFFFFFFFU, 0x00112233U) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, PTO_MAC_SRC_PORT_ID2, 0xFFFFFFFFU, 0x0001U))
        return false;

    /* On the wire: Identity2[15:0], Identity1, Identity0, each big-endian (confirmed on board) */
    pto_put_be16(pto_mac_port_id,
                 (uint16_t)AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SRC_PORT_ID2));
    pto_put_be32(pto_mac_port_id + 2, AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SRC_PORT_ID1));
    pto_put_be32(pto_mac_port_id + 6, AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_SRC_PORT_ID0));
    printf("Expected sourcePortIdentity (big-endian Identity2:Identity1:Identity0): "
           "%02X%02X%02X%02X%02X%02X%02X%02X-%02X%02X\r\n", pto_mac_port_id[0], pto_mac_port_id[1],
           pto_mac_port_id[2], pto_mac_port_id[3], pto_mac_port_id[4], pto_mac_port_id[5],
           pto_mac_port_id[6], pto_mac_port_id[7], pto_mac_port_id[8], pto_mac_port_id[9]);
    eth_pkt_set_timeout(ETH_PKT_DEFAULT_TIMEOUT_US, PTO_RX_TIMEOUT_US);
    return true;
}

static void pto_restore(void)
{
    eth_pkt_set_timeout(ETH_PKT_DEFAULT_TIMEOUT_US, ETH_PKT_DEFAULT_TIMEOUT_US);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL, pto_ctl_saved & ~PTO_CTL_PTOEN);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, PTO_MAC_LOG_MSG_INT, pto_lmi_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, pto_pfr_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, PTO_MAC_INT_ENABLE, pto_int_en_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_SUB_SEC_INCR, pto_ssir_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_TS_CONTROL, pto_tsc_saved);
}

/* Print the case result; 1 when passed (added to the pass count). */
static unsigned int pto_result(bool pass)
{
    printf("RESULT: %s\r\n", pass ? "PASS" : "FAIL");
    return pass ? 1U : 0U;
}

/* ---------- Cases ---------- */

/* Case 1/4 B2: manager, one ASYNCTRIG -> exactly 1 Sync, ASYNCTRIG self-clears. */
static bool pto_case_b2_async_trigger(void)
{
    uint64_t origin_ns[PTO_MAX_MSGS];
    bool all_ok;

    printf("\r\n--- Case 1/4 B2: manager, ASYNCEN=1, LSI=0x0F, ASYNCTRIG=1: expect 1 Sync ---\r\n");
    const bool mode_ok = pto_set_mode(PTO_TSC_MANAGER, PTO_CTL_ASYNCEN, PTO_LMI_LSI(0x0F));
    const uint32_t txdesc_before = pto_cur_txdesc();
    const uint64_t t_start_ns = pto_now_ns();       /* before the trigger */
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL,
                        AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL) | PTO_CTL_ASYNCTRIG);
    const unsigned int msg_count = pto_collect(PTO_MSG_SYNC, false, t_start_ns, PTO_RX_WINDOW_NS,
                                               origin_ns, &all_ok);
    const uint32_t pto_ctl = AX_BASE_READ_REG32(EQOS_MAC_BASE, PTO_MAC_PTO_CONTROL);
    const bool txdesc_ok = pto_txdesc_unchanged(txdesc_before);

    printf("Sync count %u (expect 1), MAC_PTO_Control 0x%08lX (ASYNCTRIG %lu), TX desc %s\r\n",
           msg_count, (unsigned long)pto_ctl,
           (unsigned long)((pto_ctl & PTO_CTL_ASYNCTRIG) != 0U), txdesc_ok ? "unchanged" : "MOVED");
    return mode_ok && msg_count == 1U && all_ok && (pto_ctl & PTO_CTL_ASYNCTRIG) == 0U && txdesc_ok;
}

/* Case 2/4 B1: manager, periodic Sync every 2^LSI = 1 s -> 3..4 Sync in 3.5 s, 1 s +-10 % apart. */
static bool pto_case_b1_periodic_sync(void)
{
    uint64_t origin_ns[PTO_MAX_MSGS];
    bool all_ok;

    printf("\r\n--- Case 2/4 B1: manager, ASYNCEN=1, LSI=0 (1 s), 3.5 s: expect 3..4 Sync ---\r\n");
    const uint64_t t_start_ns = pto_now_ns();       /* before periodic Sync starts */
    const bool mode_ok = pto_set_mode(PTO_TSC_MANAGER, PTO_CTL_ASYNCEN, PTO_LMI_LSI(0));
    const uint32_t txdesc_before = AX_BASE_READ_REG32(EQOS_DMA_BASE, PTO_DMA_CH0_CUR_TXDESC);
    const unsigned int msg_count = pto_collect(PTO_MSG_SYNC, false, t_start_ns, PTO_B1_WINDOW_NS,
                                               origin_ns, &all_ok);
    bool pass = mode_ok && msg_count >= 3U && msg_count <= 4U && all_ok &&
                pto_txdesc_unchanged(txdesc_before);

    for (unsigned int i = 1U; i < msg_count && i < PTO_MAX_MSGS; ++i) {
        const uint64_t interval_ns = origin_ns[i] - origin_ns[i - 1U];
        const bool interval_ok = interval_ns >= PTO_SYNC_INT_MIN_NS &&
                                 interval_ns <= PTO_SYNC_INT_MAX_NS;
        printf("  interval %u: %lu us (900000..1100000): %s\r\n", i,
               (unsigned long)(interval_ns / 1000U), interval_ok ? "OK" : "FAIL");
        pass = pass && interval_ok;
    }
    printf("Sync count %u (expect 3..4)\r\n", msg_count);
    return pass;
}

/* Case 3/4 A1: subordinate, software sends Sync -> MAC answers with 1 Delay_Req (TXTSSIS=1). */
static bool pto_case_a1_delay_req(const uint8_t *src_mac)
{
    uint64_t origin_ns[PTO_MAX_MSGS];
    bool all_ok;

    printf("\r\n--- Case 3/4 A1: subordinate, send Sync: expect 1 Delay_Req ---\r\n");
    const bool mode_ok = pto_set_mode(PTO_TSC_SUBORDINATE, 0U, 0U);
    pto_build_event_msg(src_mac, PTO_MSG_SYNC, 1U);
    const uint64_t t_start_ns = pto_now_ns();       /* before the Sync that triggers Delay_Req */
    const bool tx_ok = eth_egress_packet(0, pto_tx_frame, (int)PTO_EVENT_MSG_LEN) ==
                       (int)PTO_EVENT_MSG_LEN;
    const uint32_t txdesc_before = AX_BASE_READ_REG32(EQOS_DMA_BASE, PTO_DMA_CH0_CUR_TXDESC);
    const unsigned int msg_count = pto_collect(PTO_MSG_DELAY_REQ, true, t_start_ns,
                                               PTO_RX_WINDOW_NS, origin_ns, &all_ok);

    printf("Delay_Req count %u (expect 1)\r\n", msg_count);
    return mode_ok && tx_ok && msg_count == 1U && all_ok && pto_txdesc_unchanged(txdesc_before);
}

/* Case 4/4 B3: manager, software sends Delay_Req -> MAC answers with 1 Delay_Resp.
 * Our own Delay_Req comes back first: its RX timestamp is the expected receiveTimestamp. */
static bool pto_case_b3_delay_resp(const uint8_t *src_mac)
{
    const uint16_t req_seq = 2U;
    const struct eth_rx_frame *rxf = eth_pkt_last_rx(0);
    const uint8_t *p = pto_rx_frame + PTO_PTP_OFS;
    bool req_seen = false, resp_ok = true;
    uint32_t req_rx_s = 0U, req_rx_ns = 0U;
    unsigned int msg_count = 0U;
    int len;

    printf("\r\n--- Case 4/4 B3: manager, send Delay_Req: expect 1 Delay_Resp ---\r\n");
    const bool mode_ok = pto_set_mode(PTO_TSC_MANAGER, 0U, PTO_LMI_DRSYNCR(0) | PTO_LMI_LSI(0));
    pto_build_event_msg(src_mac, PTO_MSG_DELAY_REQ, req_seq);
    const bool tx_ok = eth_egress_packet(0, pto_tx_frame, (int)PTO_EVENT_MSG_LEN) ==
                       (int)PTO_EVENT_MSG_LEN;
    const uint32_t txdesc_before = pto_cur_txdesc();
    const uint64_t end_ns = pto_now_ns() + PTO_RX_WINDOW_NS;

    while ((len = pto_rx_until(end_ns)) >= 0) {
        if (!req_seen && len >= (int)PTO_HDR_MIN_LEN && pto_rx_msg_type() == PTO_MSG_DELAY_REQ &&
            memcmp(p + PTO_OFS_SRC_PORT_ID, pto_sw_port_id, PTO_PORT_ID_LEN) == 0) {
            req_seen = rxf->ts_valid;
            req_rx_s = rxf->ts_s;
            req_rx_ns = rxf->ts_ns;
            printf("  own Delay_Req RX timestamp %lu s %lu ns (valid %u)\r\n",
                   (unsigned long)req_rx_s, (unsigned long)req_rx_ns, rxf->ts_valid);
        } else if (pto_is_mac_generated(len) && pto_rx_msg_type() == PTO_MSG_DELAY_RESP) {
            const uint8_t *ts_field = p + PTO_OFS_TS;       /* receiveTimestamp */
            const uint32_t recv_s = pto_be32(ts_field + 2);
            const uint32_t recv_ns = pto_be32(ts_field + 6);
            const uint16_t seq = pto_be16(p + PTO_OFS_SEQ_ID);
            const int8_t log_msg_int = (int8_t)p[PTO_OFS_LOG_MSG_INT];
            const bool req_port_ok = memcmp(p + PTO_OFS_REQ_PORT_ID, pto_sw_port_id,
                                            PTO_PORT_ID_LEN) == 0;
            const bool body_ok = len >= (int)PTO_RESP_MIN_LEN && req_seen &&
                                 pto_be16(ts_field) == 0U && recv_s == req_rx_s &&
                                 recv_ns == req_rx_ns && req_port_ok && seq == req_seq &&
                                 log_msg_int == 0;
            printf("  receiveTimestamp %lu s %lu ns, requestingPortIdentity %s, seq %u, "
                   "logMessageInterval %d (expect DRSYNCR + LSI = 0): %s\r\n",
                   (unsigned long)recv_s, (unsigned long)recv_ns, req_port_ok ? "OK" : "FAIL",
                   (unsigned)seq, log_msg_int, body_ok ? "OK" : "FAIL");
            resp_ok = pto_check_gen_header(PTO_MSG_DELAY_RESP, PTO_PMT_DELAY_RESP) && body_ok &&
                      resp_ok;
            ++msg_count;
        } else {
            printf("  (other frame: len %d, msg %u, PMT %lu)\r\n", len, pto_rx_msg_type(),
                   (unsigned long)PTO_RDES1_PMT(rxf->rdes1));
        }
    }
    printf("Delay_Resp count %u (expect 1)\r\n", msg_count);
    return mode_ok && tx_ok && req_seen && msg_count == 1U && resp_ok &&
           pto_txdesc_unchanged(txdesc_before);
}

int eth_test_ptp_offload(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                         struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    const unsigned int case_count = 4U;
    unsigned int passes = 0U;

    printf("\r\n ========== Begin MAC PTP Offload test ==========\r\n");
    if (eth == NULL || tx_desc == NULL || rx_desc == NULL || rx_buf == NULL)
        return -1;

    pto_save_regs();
    if (!pto_setup()) {
        printf("RESULT: FAIL (setup)\r\n");
        pto_restore();
        return -1;
    }

    passes += pto_result(pto_case_b2_async_trigger());
    passes += pto_result(pto_case_b1_periodic_sync());
    passes += pto_result(pto_case_a1_delay_req(eth->cfg.mac_addr));
    passes += pto_result(pto_case_b3_delay_resp(eth->cfg.mac_addr));

    pto_restore();
    printf("\r\n========== MAC PTP Offload test: %u/%u PASS, %u failure(s) ==========\r\n",
           passes, case_count, case_count - passes);
    return (int)(case_count - passes);
}
