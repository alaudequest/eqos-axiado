#include "eth_functions_utils.h"
#include "../CM7/baremetal/eqos.h"
#include "../CM7/baremetal/eqos_hw.h"
#include <stdio.h>
#include <string.h>

/* Ixia IxTest8l_IpLenErr: RX IPv4 frames with a wrong IP total length or a
 * wrong UDP length, Receive Checksum Offload engine on (test ID 46).
 *
 * main.c includes this file AFTER the TX/RX rings are declared, brings the
 * link up with PHY auto-negotiation (MACCR.LM=0) and runs it once after USER;
 * do not add it as a separate build source.
 *
 * The Ixia sends 1000 frames of each, in this order, to the DUT MAC (static
 * MAC on the Ixia): good IPv4/UDP; IP total length larger than the bytes in
 * the frame (IP header complete, header checksum valid); UDP length different
 * from the IP payload length. MACCR.IPC=1, RSF=1, DIS_TCP_EF=1 (packets kept).
 * Each frame is sorted into its stream from its own header (no VLAN, IHL = 5),
 * then its LD status (RS1V=1) is checked. Expected, databook 11.2.2 / RDES1:
 *   good                     -> no error (IPHE=0, IPCE=0)                 = 1000
 *   IP total length > frame  -> IPCE=1, PT=001, IPHE=0                    = 1000
 *   UDP length != IP payload -> IPCE=1, PT=001                            = 1000
 *   MMCRUPGR (unicast good) = 3000
 * IPHE covers the IP header only: bad header checksum, version not matching the
 * EtherType, or fewer header bytes than IHL. A missing IP payload (total length
 * larger than the frame) is a payload length mismatch, reported as IPCE:
 * "also programmed if the length of the TCP, UDP or ICMP payload does not match
 * the expected payload length given in the IP header" (11.2.2). STM32H755 run
 * confirmed this: the IP total length stream gave IPCE=1000, IPHE=0.
 * The Ixia rate must be low enough that no frame is missed by the DMA.
 * Run: wait up to IPLEN_START_MS for the first frame, then receive for
 * IPLEN_WINDOW_MS, then read the counters. */

#define IPLEN_FRAMES_PER_STREAM  1000U
#define IPLEN_STREAMS            3U       /* good, IP total length, UDP length */
#define IPLEN_START_MS           60000U   /* time to start the Ixia script */
#define IPLEN_WINDOW_MS          10000U   /* receive window after the first frame */
#define IPLEN_RDES3_RS1V         (1u << 26)   /* RDES1 valid */
#define IPLEN_RDES1_PT_MASK      7u           /* payload type */
#define IPLEN_RDES1_PT_UDP       1u
#define IPLEN_RDES1_IPHE         (1u << 3)    /* IP header error */
#define IPLEN_RDES1_IPV4         (1u << 4)    /* IPv4 header present */
#define IPLEN_RDES1_IPCE         (1u << 7)    /* IP payload error */

/* Stream of a frame, from its header */
#define IPLEN_STREAM_GOOD        0U
#define IPLEN_STREAM_IP_LEN      1U       /* IP total length > bytes received */
#define IPLEN_STREAM_UDP_LEN     2U       /* UDP length != IP payload length */
/* MAC result of a frame, from its LD status */
#define IPLEN_RESULTS            4U
#define IPLEN_RESULT_NONE        0U
#define IPLEN_RESULT_IPHE        1U
#define IPLEN_RESULT_IPCE        2U       /* IPCE=1 with PT=UDP */
#define IPLEN_RESULT_OTHER       3U       /* RS1V=0 or any other combination */

static uint8_t iplen_rx_frame[EQOS_BUF_SIZE];
static uint32_t iplen_count[IPLEN_STREAMS][IPLEN_RESULTS];   /* frames per stream x result */

/* Stream from the header (no VLAN tag, IPv4 IHL = 5). */
static uint32_t iplen_stream(const uint8_t *f, uint32_t len)
{
    const uint32_t ip_len = ((uint32_t)f[16] << 8) | f[17];
    const uint32_t udp_len = ((uint32_t)f[38] << 8) | f[39];

    if (ip_len + 14U > len)
        return IPLEN_STREAM_IP_LEN;
    return (udp_len + 20U != ip_len) ? IPLEN_STREAM_UDP_LEN : IPLEN_STREAM_GOOD;
}

/* MAC result from the LD RDES1 / RDES3. */
static uint32_t iplen_result(uint32_t rdes1, uint32_t rdes3)
{
    if ((rdes3 & IPLEN_RDES3_RS1V) == 0U)
        return IPLEN_RESULT_OTHER;
    if ((rdes1 & (IPLEN_RDES1_IPV4 | IPLEN_RDES1_IPHE)) == (IPLEN_RDES1_IPV4 | IPLEN_RDES1_IPHE))
        return IPLEN_RESULT_IPHE;
    if ((rdes1 & IPLEN_RDES1_IPCE) != 0U && (rdes1 & IPLEN_RDES1_PT_MASK) == IPLEN_RDES1_PT_UDP)
        return IPLEN_RESULT_IPCE;
    return ((rdes1 & (IPLEN_RDES1_IPHE | IPLEN_RDES1_IPCE)) == 0U) ? IPLEN_RESULT_NONE
                                                                    : IPLEN_RESULT_OTHER;
}

/* Print one stream's row; pass when all IPLEN_FRAMES_PER_STREAM frames have result expect. */
static bool iplen_check_stream(uint32_t stream, const char *name, uint32_t expect)
{
    const uint32_t *c = iplen_count[stream];
    const bool ok = c[expect] == IPLEN_FRAMES_PER_STREAM &&
                    c[0] + c[1] + c[2] + c[3] == IPLEN_FRAMES_PER_STREAM;

    printf("  %s  %8lu  %6lu  %6lu  %6lu   %s\r\n", name, (unsigned long)c[0],
           (unsigned long)c[1], (unsigned long)c[2], (unsigned long)c[3], ok ? "OK" : "FAIL");
    return ok;
}

int eth_test_ixia_rx_ip_len_err(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                struct eqos_desc *rx_desc,
                                uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    unsigned int failures = 0U;
    uint32_t delivered = 0U;

    printf("\r\n ========== Begin Ixia IxTest8l_IpLenErr (receive) ==========\r\n");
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
    memset(iplen_count, 0, sizeof(iplen_count));

    /* ---------- 2. Counter start values (MMC: snapshot; DMA missed: read clears) ---------- */
    const uint32_t uc0 = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_UNICAST_GOOD);
    const uint32_t crc0 = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_CRC_ERROR_PACKETS);
    (void)AX_BASE_READ_REG32(EQOS_DMA_BASE, EQOS_DMA_CH0_MISSED_FRAME_COUNT);

    /* ---------- 3. Wait for the first frame ---------- */
    printf("Start IxTest8l_IpLenErr on the Ixia now (waiting %lu s).\r\n",
           (unsigned long)(IPLEN_START_MS / 1000U));
    eth_pkt_set_timeout(ETH_PKT_DEFAULT_TIMEOUT_US, IPLEN_START_MS * 1000U);
    int len = eth_ingress_packet(0, iplen_rx_frame, sizeof(iplen_rx_frame));
    if (len < 0) {
        printf("FAIL: no frame received\r\n");
        ++failures;
    } else {
        /* ---------- 4. Receive for IPLEN_WINDOW_MS, count stream x result (no printf) ---------- */
        eth_pkt_set_timeout(ETH_PKT_DEFAULT_TIMEOUT_US, 0U);    /* RX: check once */
        const uint32_t t0 = HAL_GetTick();
        for (;;) {
            if (len >= 0) {
                const struct eth_rx_frame *rxf = eth_pkt_last_rx(0);
                ++delivered;
                ++iplen_count[iplen_stream(iplen_rx_frame, (uint32_t)len)]
                             [iplen_result(rxf->rdes1, rxf->rdes3)];
            }
            if (HAL_GetTick() - t0 >= IPLEN_WINDOW_MS)
                break;
            len = eth_ingress_packet(0, iplen_rx_frame, sizeof(iplen_rx_frame));
        }

        /* ---------- 5. Check the MMC counters and the stream x result table ---------- */
        const uint32_t uc = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_UNICAST_GOOD) - uc0;
        const uint32_t crc = AX_BASE_READ_REG32(EQOS_MAC_BASE, EQOS_MMC_RX_CRC_ERROR_PACKETS) - crc0;
        const uint32_t missed = AX_BASE_READ_REG32(EQOS_DMA_BASE,
                                                   EQOS_DMA_CH0_MISSED_FRAME_COUNT);
        printf("MMC RX unicast good:      %lu (expect %lu)\r\n",
               (unsigned long)uc, (unsigned long)(IPLEN_FRAMES_PER_STREAM * IPLEN_STREAMS));
        printf("MMC RX CRC errors:        %lu (info)\r\n", (unsigned long)crc);
        printf("Info: delivered to software %lu, DMA missed %lu%s\r\n",
               (unsigned long)delivered, (unsigned long)(missed & 0x7FFU),
               (missed & (1U << 15)) ? " (overflow)" : "");
        if (uc != IPLEN_FRAMES_PER_STREAM * IPLEN_STREAMS) {
            printf("FAIL: unicast good count\r\n");
            ++failures;
        }
        printf("Stream (from header) x MAC result, expect %lu in the expected column:\r\n",
               (unsigned long)IPLEN_FRAMES_PER_STREAM);
        printf("  stream           no error    IPHE    IPCE   other\r\n");
        if (!iplen_check_stream(IPLEN_STREAM_GOOD,    "good          ", IPLEN_RESULT_NONE)) {
            printf("FAIL: good stream (expect no error)\r\n");
            ++failures;
        }
        if (!iplen_check_stream(IPLEN_STREAM_IP_LEN,  "IP len > frame", IPLEN_RESULT_IPCE)) {
            printf("FAIL: IP total length stream (expect IPCE)\r\n");
            ++failures;
        }
        if (!iplen_check_stream(IPLEN_STREAM_UDP_LEN, "UDP len bad   ", IPLEN_RESULT_IPCE)) {
            printf("FAIL: UDP length stream (expect IPCE)\r\n");
            ++failures;
        }
    }
    printf("RESULT: %s\r\n", failures == 0U ? "PASS" : "FAIL");

    /* ---------- 6. Restore MTL RXQ0, MACCR and MACPFR ---------- */
    AX_BASE_WRITE_REG32(EQOS_MTL_BASE, EQOS_MTL_RXQ0_OPERATION_MODE, mtl_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, maccr_saved);
    AX_BASE_WRITE_REG32(EQOS_MAC_BASE, EQOS_MAC_PACKET_FILTER, pfr_saved);
    printf("\r\n========== IxTest8l_IpLenErr: %s ==========\r\n",
           failures == 0U ? "PASS" : "FAIL");
    return (int)failures;
}
