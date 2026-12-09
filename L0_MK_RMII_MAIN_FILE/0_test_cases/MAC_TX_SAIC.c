#include "eth_functions_utils.h"
#include "../CM7/baremetal/eqos.h"
#include "../CM7/baremetal/eqos_hw.h"
#include <stdio.h>
#include <string.h>

/* Test : TDES3.SAIC [25:23], source address insertion / replacement per descriptor (test ID 51).
 * eth_function_stm32.c includes this file; do not add it as a separate build source.
 * MAC loopback (LM=1), 100M full duplex. Called by eth_rmii_mac_lb() after mac_start();
 * every run starts from a MAC reset.
 *
 *   Register / descriptor  Bit [pos]            Value   Function
 *   ---------------------- -------------------- ------- ------------------------------
 *   MAC_Configuration      SARC [30:28]         0       the descriptor (SAIC) controls the SA, not the register
 *   MAC_Packet_Filter      PR [0], RA [31]      0       DA = MAC Address0 passes the perfect filter only
 *   MAC_Address1_High      AE [31]              1       MAC Address1 = 02:11:22:33:44:55, different from MAC0
 *   MAC_Address1_Low       ADDRLO [31:0]        mac1
 *   TDES3 (first desc)     SAIC [25]            0 / 1   SA taken from MAC Address0 / MAC Address1
 *                          SAIC [24:23]         1 / 2   01 insert (frame without SA), 10 replace (frame with SA)
 *                          CPC [27:26]          0       MAC adds pad + FCS, so the FCS covers the new SA
 *
 * Flow:
 *   1. Setup: save 4 registers; MAC_Configuration SARC = 0; MAC_Packet_Filter PR=RA=0;
 *      MAC Address1 = mac1, AE=1
 *   2. Case k/4: send one frame with TDES3.SAIC = value; receive it; check the whole frame
 *   3. Restore: MAC_Configuration, MAC_Packet_Filter, MAC_Address1_High/Low
 *
 * Cases (expected RX frame = DA=MAC0 | SA | 88B5 | case number | pattern, 64 B, FCS stripped):
 *   1/4  SAIC=001 insert  MAC Address0  TX 58 B = DA|Type|Payload       -> SA = MAC0
 *   2/4  SAIC=010 replace MAC Address0  TX 64 B = DA|FAKE|Type|Payload  -> SA = MAC0
 *   3/4  SAIC=101 insert  MAC Address1  TX 58 B = DA|Type|Payload       -> SA = MAC1
 *   4/4  SAIC=110 replace MAC Address1  TX 64 B = DA|FAKE|Type|Payload  -> SA = MAC1
 * MAC Address1 is programmed in every case, so cases 1/2 show that SAIC[25] = 0 picks MAC0.
 *
 * Returns the failure count (0 = PASS), -1 on setup error. */

#define SAIC_RX_LEN       64U      /* expected RX length, FCS stripped (CST) */
#define SAIC_ETHERTYPE    0x88B5U

/* Descriptor field not defined in eqos_hw.h (EQoS databook names) */
#define SAIC_TDES3_SHIFT  23U      /* TDES3.SAIC [25:23] */
#define SAIC_INS_ADDR0    1U       /* 001: insert MAC Address0 */
#define SAIC_REP_ADDR0    2U       /* 010: replace with MAC Address0 */
#define SAIC_INS_ADDR1    5U       /* 101: insert MAC Address1 */
#define SAIC_REP_ADDR1    6U       /* 110: replace with MAC Address1 */

static uint8_t saic_tx_frame[SAIC_RX_LEN] __attribute__((aligned(32)));
static uint8_t saic_rx_frame[EQOS_BUF_SIZE];
static uint8_t saic_expected[SAIC_RX_LEN];

static const uint8_t saic_mac1[6]    = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t saic_fake_sa[6] = {0x02, 0xDE, 0xAD, 0xBE, 0xEF, 0x01};

static uint32_t saic_saved_cfg;
static uint32_t saic_saved_pfr;
static uint32_t saic_saved_a1h;
static uint32_t saic_saved_a1l;

/* Write the 4 saved registers back (end of test, or setup error). */
static void saic_restore(void)
{
    ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, 0xFFFFFFFFU, saic_saved_cfg);
    ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, 0xFFFFFFFFU, saic_saved_pfr);
    ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_ADDRESS1_HIGH, 0xFFFFFFFFU, saic_saved_a1h);
    ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_ADDRESS1_LOW, 0xFFFFFFFFU, saic_saved_a1l);
}

/* Build saic_expected (DA=mac0 | sa | 88B5 | k | pattern) and the frame to send:
 * insert -> no SA (58 B), replace -> fake SA the MAC must overwrite (64 B). Returns the TX length. */
static uint32_t saic_build(unsigned int k, const uint8_t *mac0, const uint8_t *sa, bool insert)
{
    static const uint8_t pattern[] = {0x17, 0x69, 0x29, 0x36, 0x98, 0x99};

    memcpy(saic_expected, mac0, 6U);
    memcpy(saic_expected + 6U, sa, 6U);
    saic_expected[12] = (uint8_t)(SAIC_ETHERTYPE >> 8);
    saic_expected[13] = (uint8_t)SAIC_ETHERTYPE;
    saic_expected[14] = (uint8_t)k;
    for (uint32_t i = 15U; i < SAIC_RX_LEN; ++i)
        saic_expected[i] = pattern[(i - 15U) % sizeof(pattern)];

    if (insert) {
        memcpy(saic_tx_frame, saic_expected, 6U);
        memcpy(saic_tx_frame + 6U, saic_expected + 12U, SAIC_RX_LEN - 12U);
        return SAIC_RX_LEN - 6U;
    }
    memcpy(saic_tx_frame, saic_expected, SAIC_RX_LEN);
    memcpy(saic_tx_frame + 6U, saic_fake_sa, 6U);
    return SAIC_RX_LEN;
}

/* One case: send one frame with TDES3.SAIC = saic_val (CPC=0), receive it, compare the whole frame.
 * Checks: TX done without ES, RX without ES, length 64, every byte. Returns true if as expected. */
static bool saic_case(unsigned int k, uint32_t saic_val, const uint8_t *mac0)
{
    const bool insert = (saic_val & 3U) == 1U;          /* SAIC [24:23]: 01 insert, 10 replace */
    const unsigned int slot = (saic_val >> 2) & 1U;     /* SAIC [25]: MAC Address0 / 1 */
    struct eth_tx_req req = {0};

    printf("\r\n--- Case %u/4: SAIC=%lu%lu%lu %s MAC Address%u, expect %lu B with SA = MAC%u ---\r\n",
           k, (unsigned long)((saic_val >> 2) & 1U), (unsigned long)((saic_val >> 1) & 1U),
           (unsigned long)(saic_val & 1U), insert ? "insert" : "replace with", slot,
           (unsigned long)SAIC_RX_LEN, slot);

    /* 1. Send with SAIC in the first descriptor, then receive */
    const uint32_t tx_len = saic_build(k, mac0, (slot == 0U) ? mac0 : saic_mac1, insert);
    req.buf1 = saic_tx_frame;
    req.len1 = tx_len;
    req.fd_tdes3 = saic_val << SAIC_TDES3_SHIFT;
    const int tx_ret = eth_egress_packet_ex(0, &req);
    const uint32_t tdes3 = eth_pkt_last_tx(0)->tdes3;
    const int rx_len = eth_ingress_packet(0, saic_rx_frame, sizeof(saic_rx_frame));
    const uint32_t rdes3 = eth_pkt_last_rx(0)->rdes3;

    /* 2. Check piece by piece */
    const bool tx_ok  = (tx_ret == (int)tx_len) && ((tdes3 & EQOS_TDES3_WB_ES) == 0U);
    const bool rx_ok  = (rx_len > 0) && ((rdes3 & EQOS_RDES3_WB_ES) == 0U);
    const bool len_ok = (rx_len == (int)SAIC_RX_LEN);
    uint32_t bad = SAIC_RX_LEN;                          /* first byte that differs */
    for (uint32_t i = 0U; len_ok && i < SAIC_RX_LEN; ++i) {
        if (saic_rx_frame[i] != saic_expected[i]) {
            bad = i;
            break;
        }
    }
    const bool frame_ok = len_ok && (bad == SAIC_RX_LEN);
    const bool pass = tx_ok && rx_ok && len_ok && frame_ok;

    /* 3. One line + the failed checks */
    printf("TX ret=%d TDES3=0x%08lX, RX len=%d RDES3=0x%08lX, SA:", tx_ret,
           (unsigned long)tdes3, rx_len, (unsigned long)rdes3);
    for (int i = 6; i < 12 && i < rx_len; ++i)
        printf(" %02X", (unsigned int)saic_rx_frame[i]);
    printf("\r\n");
    if (len_ok && !frame_ok)
        printf("byte %lu: expected %02X, got %02X\r\n", (unsigned long)bad,
               (unsigned int)saic_expected[bad], (unsigned int)saic_rx_frame[bad]);
    if (!pass)
        printf("failed:%s%s%s%s\r\n", tx_ok ? "" : " TX", rx_ok ? "" : " RX",
               len_ok ? "" : " length", (frame_ok || !len_ok) ? "" : " frame");
    printf("RESULT: %s\r\n", pass ? "PASS" : "FAIL");
    return pass;
}

int eth_test_mac_tx_saic(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                         struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    const unsigned int case_count = 4U;
    unsigned int passes = 0U;

    printf("\r\n ========== Begin TDES3 SAIC test (MAC loopback) ==========\r\n");
    if (eth == NULL || tx_desc == NULL || rx_desc == NULL || rx_buf == NULL)
        return -1;
    const uint8_t *mac0 = eth->cfg.mac_addr;            /* DA = MAC0: passes the perfect filter */

    /* ---------- 1. Setup: SARC = 0, perfect filter only, MAC Address1 = saic_mac1 ---------- */
    saic_saved_cfg = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION);
    saic_saved_pfr = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER);
    saic_saved_a1h = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_ADDRESS1_HIGH);
    saic_saved_a1l = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_ADDRESS1_LOW);
    if (!ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, EQOS_MAC_CFG_SARC_MASK, 0U) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER,
                        EQOS_MAC_PKT_FILTER_PR | EQOS_MAC_PKT_FILTER_RA, 0U) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_ADDRESS1_HIGH, 0xFFFFFFFFU,
                        EQOS_MAC_ADDR_HIGH_AE | ((uint32_t)saic_mac1[5] << 8) | saic_mac1[4]) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_ADDRESS1_LOW, 0xFFFFFFFFU,
                        ((uint32_t)saic_mac1[3] << 24) | ((uint32_t)saic_mac1[2] << 16) |
                        ((uint32_t)saic_mac1[1] << 8) | saic_mac1[0])) {
        printf("RESULT: FAIL (setup)\r\n");
        saic_restore();
        return -1;
    }

    /* ---------- 2..5. Case 1/4 .. 4/4 ---------- */
    passes += saic_case(1U, SAIC_INS_ADDR0, mac0);
    passes += saic_case(2U, SAIC_REP_ADDR0, mac0);
    passes += saic_case(3U, SAIC_INS_ADDR1, mac0);
    passes += saic_case(4U, SAIC_REP_ADDR1, mac0);

    /* ---------- 6. Restore ---------- */
    saic_restore();

    printf("\r\n========== SAIC test: %u/%u PASS, %u failure(s) ==========\r\n",
           passes, case_count, case_count - passes);
    return (int)(case_count - passes);
}
