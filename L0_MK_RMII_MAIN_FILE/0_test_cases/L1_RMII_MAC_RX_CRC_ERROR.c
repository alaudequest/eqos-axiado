#include "eth_functions_utils.h"
#include "../CM7/baremetal/eqos_hw.h"
#include <stdio.h>

/* MAC RX CRC error test (test ID 6), internal MAC loopback, 100 Mbps full duplex.
 * eth_function_stm32.c includes this file; do not add it as a separate build source.
 * eth_rmii_mac_lb() calls it after mac_start(); every run starts from a MAC reset.
 * 1. Setup: MAC_Packet_Filter = 0 (DA = MAC0 only),
 *    MTL_RxQ0_Operation_Mode FEP = 0 (error packets dropped), RSF = 1,
 *    MMC_Control RSTONRD = 0, CNTFREEZ = 0 (counters run, delta is read).
 * 2. Case 1: 64-byte frame, DA = SA = MAC0, bytes 60..63 = FCS with one bit
 *    flipped, sent with TDES3.CPC = 10 (no CRC insertion): the bad FCS goes on the wire.
 *    Expect: TX done without error, no RX descriptor, Rx_CRC_Error_Packets + 1.
 * Registers restored at the end. Returns the failure count, -1 on setup error. */

#define CRCERR_FRAME_LEN        64U
#define CRCERR_FCS_OFFSET       (CRCERR_FRAME_LEN - 4U)

/* Registers not defined in eqos_hw.h (EQoS databook names) */
#define CRCERR_MMC_CONTROL      0x700u      /* MMC_Control */
#define CRCERR_MMC_RSTONRD      (1u << 2)   /* reset on read */
#define CRCERR_MMC_CNTFREEZ     (1u << 3)   /* freeze counters */

static uint8_t crcerr_tx_frame[CRCERR_FRAME_LEN] __attribute__((aligned(32)));
static uint8_t crcerr_rx_frame[EQOS_BUF_SIZE];

/* Write the Ethernet FCS (CRC-32, reflected 0xEDB88320) of frame[0..len-1] into
 * frame[len..len+3], with bit 0 flipped so the receiver sees a CRC error. */
static void crcerr_put_bad_fcs(uint8_t *frame, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFU;

    for (uint32_t i = 0U; i < len; ++i) {
        crc ^= frame[i];
        for (unsigned int bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
    }
    crc = ~crc ^ 1U;                                /* one bit wrong */
    for (unsigned int i = 0U; i < 4U; ++i)
        frame[len + i] = (uint8_t)(crc >> (8U * i));
}

int eth_test_mac_rx_crc_error(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                              struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    static const uint8_t pattern[] = {0x17, 0x69, 0x29, 0x36, 0x98, 0x99};
    const unsigned int case_count = 1U;
    unsigned int passes = 0U;
    struct eth_tx_req req = {0};
    bool pass;

    printf("\r\n ========== Begin MAC RX CRC Error test ==========\r\n");
    if (eth == NULL || tx_desc == NULL || rx_desc == NULL || rx_buf == NULL)
        return -1;

    /* ---------- 1. Setup: filter, MTL RX queue 0 (FEP = 0), MMC counters run ---------- */
    const uint32_t pfr_saved  = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER);
    const uint32_t rxqm_saved = AX_BASE_READ_REG32(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE);
    const uint32_t mmcc_saved = AX_BASE_READ_REG32(EQOS_MAC_BASE, CRCERR_MMC_CONTROL);
    if (!ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, 0xFFFFFFFFU, 0U) ||
        !ETH_REG_UPDATE(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE,
                        EQOS_MTL_RXQ_FEP, EQOS_MTL_RXQ_RSF) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, CRCERR_MMC_CONTROL,
                        CRCERR_MMC_RSTONRD | CRCERR_MMC_CNTFREEZ, 0U)) {
        printf("RESULT: FAIL (setup readback)\r\n");
        return -1;
    }

    /* ---------- 2. Case 1: bad FCS, FEP = 0 -> dropped, Rx_CRC_Error_Packets + 1 ---------- */
    printf("\r\n--- Case 1/1: 64 B with bad FCS, CPC = 10, FEP = 0: expect no RX, CRC count +1 ---\r\n");
    if (eth_construct_frame(crcerr_tx_frame, sizeof(crcerr_tx_frame), CRCERR_FRAME_LEN,
                            eth->cfg.mac_addr, eth->cfg.mac_addr, 0x88B5U,
                            pattern, sizeof(pattern)) == 0U)
        return -1;
    crcerr_put_bad_fcs(crcerr_tx_frame, CRCERR_FCS_OFFSET);

    const uint32_t crc_before = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_CRC_ERROR_PACKETS);
    req.buf1 = crcerr_tx_frame;
    req.len1 = CRCERR_FRAME_LEN;
    req.fd_tdes3 = EQOS_TDES3_CPC;                  /* no CRC insertion: bad FCS on the wire */
    const int tx = eth_egress_packet_ex(0, &req);
    const uint32_t tdes3 = eth_pkt_last_tx(0)->tdes3;
    const int rx = eth_ingress_packet(0, crcerr_rx_frame, sizeof(crcerr_rx_frame));
    const uint32_t rdes3 = eth_pkt_last_rx(0)->rdes3;
    const uint32_t crc_delta = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_CRC_ERROR_PACKETS) -
                               crc_before;

    printf("TX ret %d, TDES3 0x%08lX (ES %s)\r\n", tx, (unsigned long)tdes3,
           (tdes3 & EQOS_TDES3_WB_ES) ? "1: FAIL" : "0: OK");
    printf("RX ret %d (expect %d: no frame), RDES3 0x%08lX\r\n", rx, ETH_PKT_ETIMEOUT,
           (unsigned long)rdes3);
    printf("Rx_CRC_Error_Packets delta %lu (expect 1)\r\n", (unsigned long)crc_delta);
    pass = tx == (int)CRCERR_FRAME_LEN && (tdes3 & EQOS_TDES3_WB_ES) == 0U &&
           rx == ETH_PKT_ETIMEOUT && crc_delta == 1U;
    printf("RESULT: %s\r\n", pass ? "PASS" : "FAIL");
    passes += pass;

    /* ---------- 3. Restore ---------- */
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, pfr_saved);
    AX_BASE_WRITE_REG32(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE, rxqm_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, CRCERR_MMC_CONTROL, mmcc_saved);

    printf("\r\n========== MAC RX CRC Error test: %u/%u PASS, %u failure(s) ==========\r\n",
           passes, case_count, case_count - passes);
    return (int)(case_count - passes);
}
