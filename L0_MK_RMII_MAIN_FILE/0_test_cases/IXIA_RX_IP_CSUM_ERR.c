#include "eth_functions_utils.h"
#include "../CM7/baremetal/eqos.h"
#include "../CM7/baremetal/eqos_hw.h"
#include <stdio.h>
#include <string.h>

/* Ixia IxTest8k_IpCsumErr: RX IPv4 header, UDP and TCP checksum errors with
 * the Receive Checksum Offload engine on, error packets kept (test ID 44).
 *
 * main.c includes this file AFTER the TX/RX rings are declared, brings the
 * link up with PHY auto-negotiation (MACCR.LM=0) and runs it once after USER;
 * do not add it as a separate build source.
 *
 * Covers SGMII_MTL_RX_DISABLE_DROP_TCP_CHECKSUM_ERR, SGMII_MAC_RX_IPV4_HEADER_ERROR,
 * SGMII_MAC_RX_UDP_ERROR and SGMII_MAC_RX_TCP_ERROR.
 * The Ixia sends 1000 frames of each, in this order, to the DUT MAC (static
 * MAC on the Ixia): good IPv4/UDP, bad IPv4 header checksum, bad UDP checksum,
 * bad TCP checksum. MACCR.IPC=1 turns the RX COE on. MTL RXQ0 RSF=1 and
 * DIS_TCP_EF=1 (main.c sets both; read back here): packets whose only error is
 * a checksum error are not dropped and reach the descriptor.
 * The H755 MMC has no IPC counters (full EQOS: RxIPv4_Header_Error_Packets
 * 0x814, RxUDP_Error_Packets 0x834, RxTCP_Error_Packets 0x83C), so the STM32
 * counts the LD write-back status (databook Table 17-26), valid when RS1V=1:
 *   RDES1.IPV4=1 and IPHE=1                -> 1000 (header error, PT=000)
 *   RDES1.IPCE=1 and PT=001 (UDP)          -> 1000
 *   RDES1.IPCE=1 and PT=010 (TCP)          -> 1000
 *   MMCRUPGR (unicast good) = 4000 (a checksum error is not a MAC error)
 * The Ixia rate must be low enough that no frame is missed by the DMA.
 * Run: wait up to CSUM_START_MS for the first frame, then receive for
 * CSUM_WINDOW_MS, then read the counters. */

#define CSUM_FRAMES_PER_STREAM  1000U
#define CSUM_STREAMS            4U       /* good, IPv4 hdr, UDP, TCP */
#define CSUM_START_MS           60000U   /* time to start the Ixia script */
#define CSUM_WINDOW_MS          10000U   /* receive window after the first frame */
#define CSUM_RDES3_RS1V         (1u << 26)   /* RDES1 valid */
#define CSUM_RDES1_PT_MASK      7u           /* payload type */
#define CSUM_RDES1_PT_UDP       1u
#define CSUM_RDES1_PT_TCP       2u
#define CSUM_RDES1_IPHE         (1u << 3)    /* IP header error */
#define CSUM_RDES1_IPV4         (1u << 4)    /* IPv4 header present */
#define CSUM_RDES1_IPCE         (1u << 7)    /* IP payload error */

/* Debug: keep status and first bytes of packets CSUM_DBG_FIRST .. +CSUM_DBG_COUNT-1
 * (2000 = last IPv4 header error, 2001 = first UDP error, 2002 = next UDP error),
 * printed after the receive window (no printf inside the window). */
#define CSUM_DBG_FIRST          2000U
#define CSUM_DBG_COUNT          3U
#define CSUM_DBG_BYTES          64U

static uint8_t csum_rx_frame[EQOS_BUF_SIZE];
static uint8_t csum_dbg_bytes[CSUM_DBG_COUNT][CSUM_DBG_BYTES];
static uint32_t csum_dbg_len[CSUM_DBG_COUNT];
static uint32_t csum_dbg_rdes[CSUM_DBG_COUNT][4];      /* LD RDES0..3 */
static uint32_t csum_dbg_desc[CSUM_DBG_COUNT][2];      /* desc_used, desc_dropped */
static bool csum_dbg_seen[CSUM_DBG_COUNT];

/* Keep packet number pkt_no (1 = first received) when it is in the debug range. */
static void csum_dbg_capture(uint32_t pkt_no, int len)
{
    const struct eth_rx_frame *rxf = eth_pkt_last_rx(0);
    const uint32_t i = pkt_no - CSUM_DBG_FIRST;

    if (pkt_no < CSUM_DBG_FIRST || i >= CSUM_DBG_COUNT)
        return;
    csum_dbg_seen[i] = true;
    csum_dbg_len[i] = (uint32_t)len;
    csum_dbg_rdes[i][0] = rxf->rdes0;
    csum_dbg_rdes[i][1] = rxf->rdes1;
    csum_dbg_rdes[i][2] = rxf->rdes2;
    csum_dbg_rdes[i][3] = rxf->rdes3;
    csum_dbg_desc[i][0] = rxf->desc_used;
    csum_dbg_desc[i][1] = rxf->desc_dropped;
    memcpy(csum_dbg_bytes[i], csum_rx_frame,
           (uint32_t)len < CSUM_DBG_BYTES ? (uint32_t)len : CSUM_DBG_BYTES);
}

/* Print the kept packets: descriptor status decoded, header fields, hex dump.
 * Offsets assume no VLAN tag and IPv4 IHL = 5 (both printed to confirm). */
static void csum_dbg_print(void)
{
    for (uint32_t i = 0U; i < CSUM_DBG_COUNT; ++i) {
        const uint8_t *f = csum_dbg_bytes[i];
        const uint32_t r1 = csum_dbg_rdes[i][1];
        const uint32_t r3 = csum_dbg_rdes[i][3];

        printf("\r\n--- Debug packet %lu ---\r\n", (unsigned long)(CSUM_DBG_FIRST + i));
        if (!csum_dbg_seen[i]) {
            printf("  not received\r\n");
            continue;
        }
        printf("  len %lu, desc used %lu, dropped %lu\r\n", (unsigned long)csum_dbg_len[i],
               (unsigned long)csum_dbg_desc[i][0], (unsigned long)csum_dbg_desc[i][1]);
        printf("  RDES0 0x%08lX RDES1 0x%08lX RDES2 0x%08lX RDES3 0x%08lX\r\n",
               (unsigned long)csum_dbg_rdes[i][0], (unsigned long)r1,
               (unsigned long)csum_dbg_rdes[i][2], (unsigned long)r3);
        printf("  RDES1: PT %lu IPHE %lu IPV4 %lu IPV6 %lu IPCB %lu IPCE %lu\r\n",
               (unsigned long)(r1 & CSUM_RDES1_PT_MASK), (unsigned long)((r1 >> 3) & 1U),
               (unsigned long)((r1 >> 4) & 1U), (unsigned long)((r1 >> 5) & 1U),
               (unsigned long)((r1 >> 6) & 1U), (unsigned long)((r1 >> 7) & 1U));
        printf("  RDES3: RS0V %lu RS1V %lu RS2V %lu LD %lu FD %lu ES %lu PL %lu\r\n",
               (unsigned long)((r3 >> 25) & 1U), (unsigned long)((r3 >> 26) & 1U),
               (unsigned long)((r3 >> 27) & 1U), (unsigned long)((r3 >> 28) & 1U),
               (unsigned long)((r3 >> 29) & 1U), (unsigned long)((r3 >> 15) & 1U),
               (unsigned long)(r3 & 0x7FFFU));
        printf("  EtherType 0x%02X%02X, IP ver/IHL 0x%02X, IP len %u, IP ID 0x%02X%02X, "
               "proto 0x%02X, IP csum 0x%02X%02X\r\n", f[12], f[13], f[14],
               ((unsigned)f[16] << 8) | f[17], f[18], f[19], f[23], f[24], f[25]);
        printf("  L4 ports %u -> %u, UDP len / TCP seq hi 0x%02X%02X, UDP csum 0x%02X%02X, "
               "TCP csum 0x%02X%02X\r\n", ((unsigned)f[34] << 8) | f[35],
               ((unsigned)f[36] << 8) | f[37], f[38], f[39], f[40], f[41], f[50], f[51]);
        printf("  bytes 0..%u:", (unsigned)(CSUM_DBG_BYTES - 1U));
        for (uint32_t b = 0U; b < CSUM_DBG_BYTES; ++b)
            printf("%s%02X", (b % 16U) == 0U ? "\r\n    " : " ", f[b]);
        printf("\r\n");
    }
}

int eth_test_ixia_rx_ip_csum_err(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                 struct eqos_desc *rx_desc,
                                 uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    unsigned int failures = 0U;
    uint32_t delivered = 0U;
    uint32_t hdr_err = 0U;      /* IPV4=1, IPHE=1 */
    uint32_t udp_err = 0U;      /* IPCE=1, PT=UDP */
    uint32_t tcp_err = 0U;      /* IPCE=1, PT=TCP */

    printf("\r\n ========== Begin Ixia IxTest8k_IpCsumErr (receive) ==========\r\n");
    if (eth == NULL || tx_desc == NULL || rx_desc == NULL || rx_buf == NULL)
        return -1;

    /* ---------- 1. Setup: bind CH0 rings, no promiscuous mode, RX COE on, keep checksum-error packets ---------- */
    if (eth_pkt_ring_init(0, tx_desc, EQOS_TX_DESC_COUNT,
                          rx_desc, EQOS_RX_DESC_COUNT, rx_buf) != EQOS_OK) {
        printf("FAIL: eth_pkt_ring_init\r\n");
        return -1;
    }
    const uint32_t pfr_saved = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER);
    const uint32_t maccr_saved = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION);
    const uint32_t mtl_saved = AX_BASE_READ_REG32(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE);
    if (!ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, EQOS_MAC_PKT_FILTER_PR, 0U) ||
        !ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, 0U, EQOS_MAC_CFG_IPC) ||
        !ETH_REG_UPDATE(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE,
                        0U, EQOS_MTL_RXQ_RSF | EQOS_MTL_RXQ_DISTCPEF)) {
        printf("FAIL: MACPFR / MACCR.IPC / MTL DIS_TCP_EF setup readback\r\n");
        AX_BASE_WRITE_REG32(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE, mtl_saved);
        AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, maccr_saved);
        AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, pfr_saved);
        return -1;
    }

    /* ---------- 2. Counter start values (MMC: snapshot; DMA missed: read clears) ---------- */
    const uint32_t uc0 = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_UNICAST_GOOD);
    const uint32_t crc0 = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_CRC_ERROR_PACKETS);
    (void)AX_BASE_READ_REG32(EQOS_DMA_BASE, EQOS_DMA_CH0_MISSED_FRAME_COUNT);

    /* ---------- 3. Wait for the first frame ---------- */
    printf("Start IxTest8k_IpCsumErr on the Ixia now (waiting %lu s).\r\n",
           (unsigned long)(CSUM_START_MS / 1000U));
    eth_pkt_set_timeout(ETH_PKT_DEFAULT_TIMEOUT_US, CSUM_START_MS * 1000U);
    int len = eth_ingress_packet(0, csum_rx_frame, sizeof(csum_rx_frame));
    if (len < 0) {
        printf("FAIL: no frame received\r\n");
        ++failures;
    } else {
        /* ---------- 4. Receive for CSUM_WINDOW_MS, count LD status (no printf) ---------- */
        eth_pkt_set_timeout(ETH_PKT_DEFAULT_TIMEOUT_US, 0U);    /* RX: check once */
        const uint32_t t0 = HAL_GetTick();
        for (;;) {
            if (len >= 0) {
                const uint32_t rdes1 = eth_pkt_last_rx(0)->rdes1;
                const uint32_t pt = rdes1 & CSUM_RDES1_PT_MASK;
                ++delivered;
                // csum_dbg_capture(delivered, len);
                if ((eth_pkt_last_rx(0)->rdes3 & CSUM_RDES3_RS1V) != 0U) {
                    if ((rdes1 & (CSUM_RDES1_IPV4 | CSUM_RDES1_IPHE)) ==
                        (CSUM_RDES1_IPV4 | CSUM_RDES1_IPHE))
                        ++hdr_err;
                    else if ((rdes1 & CSUM_RDES1_IPCE) != 0U && pt == CSUM_RDES1_PT_UDP)
                        ++udp_err;
                    else if ((rdes1 & CSUM_RDES1_IPCE) != 0U && pt == CSUM_RDES1_PT_TCP)
                        ++tcp_err;
                }
            }
            if (HAL_GetTick() - t0 >= CSUM_WINDOW_MS)
                break;
            len = eth_ingress_packet(0, csum_rx_frame, sizeof(csum_rx_frame));
        }

        /* ---------- 5. Check the MMC counters and the LD status counts ---------- */
        const uint32_t uc = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_UNICAST_GOOD) - uc0;
        const uint32_t crc = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_CRC_ERROR_PACKETS) - crc0;
        const uint32_t missed = AX_BASE_READ_REG32(EQOS_DMA_BASE,
                                                   EQOS_DMA_CH0_MISSED_FRAME_COUNT);
        printf("MMC RX unicast good:      %lu (expect %lu)\r\n",
               (unsigned long)uc, (unsigned long)(CSUM_FRAMES_PER_STREAM * CSUM_STREAMS));
        printf("MMC RX CRC errors:        %lu (info)\r\n", (unsigned long)crc);
        printf("Info: delivered to software %lu, DMA missed %lu%s\r\n",
               (unsigned long)delivered, (unsigned long)(missed & 0x7FFU),
               (missed & (1U << 15)) ? " (overflow)" : "");
        printf("IPv4 header error (IPHE): %lu (expect %lu)\r\n",
               (unsigned long)hdr_err, (unsigned long)CSUM_FRAMES_PER_STREAM);
        printf("UDP error (IPCE, PT=UDP): %lu (expect %lu)\r\n",
               (unsigned long)udp_err, (unsigned long)CSUM_FRAMES_PER_STREAM);
        printf("TCP error (IPCE, PT=TCP): %lu (expect %lu)\r\n",
               (unsigned long)tcp_err, (unsigned long)CSUM_FRAMES_PER_STREAM);
        // csum_dbg_print();
        if (uc != CSUM_FRAMES_PER_STREAM * CSUM_STREAMS) {
            printf("FAIL: unicast good count\r\n");
            ++failures;
        }
        if (hdr_err != CSUM_FRAMES_PER_STREAM) {
            printf("FAIL: IPv4 header error count\r\n");
            ++failures;
        }
        if (udp_err != CSUM_FRAMES_PER_STREAM) {
            printf("FAIL: UDP error count\r\n");
            ++failures;
        }
        if (tcp_err != CSUM_FRAMES_PER_STREAM) {
            printf("FAIL: TCP error count\r\n");
            ++failures;
        }
    }
    printf("RESULT: %s\r\n", failures == 0U ? "PASS" : "FAIL");

    /* ---------- 6. Restore MTL RXQ0, MACCR and MACPFR ---------- */
    AX_BASE_WRITE_REG32(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE, mtl_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, maccr_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, pfr_saved);
    printf("\r\n========== IxTest8k_IpCsumErr: %s ==========\r\n",
           failures == 0U ? "PASS" : "FAIL");
    return (int)failures;
}
