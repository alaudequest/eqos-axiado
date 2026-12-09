#include "eth_qos_function.h"

/* Private copies: the ones in eth_functions.c are static (not visible here) */
#define ETH_DMA_CH_STRIDE            0x80U        /* DMA_CH(#i) registers at +0x80*i */
#define ETH_TX_PIECE_MAX             0x3FFFU      /* TDES2.B1L [13:0] */
#define ETH_TX_SLOT_TIMEOUT_US       5000U        /* wait for DMA to free a slot */
#define ETH_RX_NEXT_DESC_TIMEOUT_US  1000U        /* max gap LD -> context descriptor */
#define ETH_RDES3_WB_RS1V            (1u << 26)   /* write-back: RDES1 valid */

struct eth_ring {
    struct eqos_desc *desc;
    uint8_t (*buf)[EQOS_BUF_SIZE];   /* RX only */
    uint32_t count;
    uint32_t head;                   /* next slot to fill (TX) / to read (RX) */
};

static struct eth_ring tx_ring[ETH_MAX_CH];
static struct eth_ring rx_ring[ETH_MAX_CH];
static struct eth_tx_frame last_tx[ETH_MAX_CH];
static struct eth_rx_frame last_rx[ETH_MAX_CH];
static uint32_t pkt_tx_timeout_us = ETH_PKT_DEFAULT_TIMEOUT_US;
static uint32_t pkt_rx_timeout_us = ETH_PKT_DEFAULT_TIMEOUT_US;

const eth_packet_t eth_packet_default = {
    .type        = ETH_TEST_ETHER_TYPE,          /* 0x88B5: L2 only */
    .dest_mac    = ETH_TEST_SRC_MAC,                 /* MAC_Address0: passes the DA filter */
    .src_mac     = { 0x02, 0xbb, 0xbb, 0xbb, 0xbb, 0xbb },
    .payload_len = ETH_TEST_TRAFFIC_SIZE,
    .pattern     = ETH_TEST_TEST_TRAFFIC_PATTERN,
};

static bool eth_ch_valid(int ch)
{
    return ch >= 0 && ch < (int)ETH_MAX_CH;
}

static bool eth_desc_wait_own(const struct eqos_desc *desc, uint32_t timeout_us,
                              uint32_t *des3)
{
    for (uint32_t elapsed = 0U;; ++elapsed) {
        *des3 = desc->des3;
        if ((*des3 & EQOS_DES3_OWN) == 0U) {
            __DSB();
            return true;
        }
        if (elapsed >= timeout_us)
            return false;
        eqos_udelay(1U);
    }
}

static uint32_t eth_ring_next(const struct eth_ring *r, uint32_t idx)
{
    return (idx + 1U == r->count) ? 0U : idx + 1U;   /* any ring size, not only 2^n */
}

int eqos_pkt_ring_init(int ch, struct eqos_desc *tx_desc, uint32_t tx_count,
                       struct eqos_desc *rx_desc, uint32_t rx_count,
                       uint8_t rx_buf[][EQOS_BUF_SIZE])
{
    if (!eth_ch_valid(ch) || tx_desc == NULL || rx_desc == NULL || rx_buf == NULL ||
        tx_count < 2U || rx_count < 2U)
        return ETH_PKT_EINVAL;

    tx_ring[ch] = (struct eth_ring){ .desc = tx_desc, .buf = NULL,
                                     .count = tx_count, .head = 0U };
    rx_ring[ch] = (struct eth_ring){ .desc = rx_desc, .buf = rx_buf,
                                     .count = rx_count, .head = 0U };
    memset(&last_tx[ch], 0, sizeof(last_tx[ch]));
    memset(&last_rx[ch], 0, sizeof(last_rx[ch]));
    return EQOS_OK;
}

/* How to get WriteBack status from LAST DESCRIPTOR in test case.c
* const int rx_len = eqos_ingress_packet(0, buf, sizeof(buf));
* struct eth_rx_frame rx = eqos_pkt_last_rx(0);
* if ((rx.rdes3 & EQOS_RDES3_WB_ES) != 0U) { ... }
*/
struct eth_tx_frame eqos_pkt_last_tx(int ch)
{
    struct eth_tx_frame status = {0};          /* invalid ch: all 0 */

    if (eth_ch_valid(ch))
        status = last_tx[ch];
    return status;
}

struct eth_rx_frame eqos_pkt_last_rx(int ch)
{
    struct eth_rx_frame status = {0};          /* invalid ch: all 0 */

    if (eth_ch_valid(ch))
        status = last_rx[ch];
    return status;
}

/* ===================== TX: one descriptor ===================== */

/* Wait until the DMA closes the descriptor, then collect the status.
 * Returns false on timeout. */
static bool eqos_tx_wait_done(const struct eqos_desc *desc, struct eth_tx_frame *status)
{
    uint32_t des3;

    if (!eth_desc_wait_own(desc, pkt_tx_timeout_us, &des3))
        return false;
    status->tdes3 = des3;                                        /* ES, JT, UF, LC, EC, IHE ... */
    if ((des3 & EQOS_TDES3_WB_TTSS) != 0U) {
        status->ts_ns = desc->des0;
        status->ts_s = desc->des1;
        status->ts_valid = true;
    }
    return true;
}

/* Fill TDES0..TDES2, then TDES3 with OWN last. */
static void eqos_tx_desc_fill(struct eqos_desc *desc, const unsigned char buf[], uint32_t len)
{
    desc->des0 = (uint32_t)(uintptr_t)buf;                       /* zero copy */
    desc->des1 = 0U;                                             /* no buffer 2 */
    desc->des2 = len & EQOS_TDES2_B1L_MASK;
    __DSB();                                                     /* words before OWN */
    desc->des3 = EQOS_TDES3_OWN | EQOS_TDES3_FD | EQOS_TDES3_LD |
                 (len & EQOS_TDES3_FL_MASK);
    __DSB();                                                     /* OWN before the tail write */
}

/*
 * eqos_egress_packet() - send one frame from buf (zero copy) on DMA channel ch.
 * One normal descriptor (FD + LD), buffer 1 only: len <= 16383.
 * Returns len, ETH_PKT_EINVAL or ETH_PKT_ETIMEOUT.
 * TDES3 status is not judged: read eqos_pkt_last_tx(ch).tdes3.
 */
int eqos_egress_packet(int ch, const unsigned char buf[], int len)
{
    if (!eth_ch_valid(ch) || tx_ring[ch].desc == NULL ||
        buf == NULL || len <= 0 || (uint32_t)len > ETH_TX_PIECE_MAX)
        return ETH_PKT_EINVAL;

    struct eth_ring *ring = &tx_ring[ch];
    struct eth_tx_frame *status = &last_tx[ch];
    const uint32_t idx = ring->head;
    struct eqos_desc *desc = &ring->desc[idx];
    uint32_t des3;

    memset(status, 0, sizeof(*status));

    /* 1. Slot free (ring full or previous frame still owned by DMA). */
    if (!eth_desc_wait_own(desc, ETH_TX_SLOT_TIMEOUT_US, &des3))
        return ETH_PKT_ETIMEOUT;

    /* 2. Fill the descriptor and give it to the DMA. */
    eqos_tx_desc_fill(desc, buf, (uint32_t)len);

    /* 3. Move head and write the TX tail: wakes the DMA of ch. */
    ring->head = eth_ring_next(ring, idx);
    AX_BASE_WRITE_REG32(EQOS_DMA_BASE,
                        EQOS_DMA_CH0_TXDESC_TAIL_PTR + (uint32_t)ch * ETH_DMA_CH_STRIDE,
                        (uint32_t)(uintptr_t)&ring->desc[ring->head]);
    status->desc_used = 1U;

    /* 4. Wait for completion, collect the status. */
    if (!eqos_tx_wait_done(desc, status))
        return ETH_PKT_ETIMEOUT;
    return len;
}

/* ===================== RX: one descriptor ===================== */

/* Rebuild all four words, publish OWN last, then wake DMA with the tail. */
static void eth_ring_rx_rearm(int ch, struct eth_ring *r, uint32_t idx)
{
    struct eqos_desc *d = &r->desc[idx];

    d->des0 = (uint32_t)(uintptr_t)r->buf[idx];
    d->des1 = 0U;
    d->des2 = 0U;
    __DSB();
    d->des3 = EQOS_RDES3_OWN | EQOS_RDES3_BUF1V;
    __DSB();
    AX_BASE_WRITE_REG32(EQOS_DMA_BASE,
                        EQOS_DMA_CH0_RXDESC_TAIL_PTR + (uint32_t)ch * ETH_DMA_CH_STRIDE,
                        (uint32_t)(uintptr_t)d);
}

/* Give the descriptor at head back to the DMA and move head. */
static void eth_rx_desc_release(int channel, struct eth_ring *rx_ring)
{
    const uint32_t descriptor_index = rx_ring->head;

    eth_ring_rx_rearm(channel, rx_ring, descriptor_index);
    rx_ring->head = eth_ring_next(rx_ring, descriptor_index);
}

/*
 * RX timestamp. Called after the frame descriptor is released, so head points
 * at the next descriptor. The DMA writes the timestamp there, in a context
 * descriptor (CTXT = 1, RDES0 = ns, RDES1 = s), only when the frame descriptor
 * has RDES3.RS1V = 1 and RDES1.TSA = 1 (MAC_Timestamp_Control.TSENA = 1).
 *   - context descriptor in time: read, release it, desc_used = 2
 *   - next descriptor is a frame (CTXT = 0): nothing consumed
 *   - not written in time: nothing consumed; if it arrives later, step 1 of
 *     eqos_ingress_packet() skips it as a stray context descriptor
 * ts_valid = 0 when RDES0 = RDES1 = 0xFFFFFFFF (corrupted timestamp).
 */
static void eth_rx_ts_fetch(int channel, struct eth_ring *rx_ring,
                            struct eth_rx_frame *frame_status)
{
    if ((frame_status->rdes3 & ETH_RDES3_WB_RS1V) == 0U ||
        (frame_status->rdes1 & EQOS_RDES1_WB_TSA) == 0U)
        return;

    const struct eqos_desc *context_descriptor =
        &rx_ring->desc[rx_ring->head];
    uint32_t context_rdes3_writeback;
    if (!eth_desc_wait_own(context_descriptor, ETH_RX_NEXT_DESC_TIMEOUT_US,
                           &context_rdes3_writeback) ||
        (context_rdes3_writeback & EQOS_RDES3_WB_CTXT) == 0U) {
        ETH_PRINTF_L3("RX: TSA = 1 but no context descriptor\r\n");
        return;
    }

    frame_status->ts_ns = context_descriptor->des0;
    frame_status->ts_s  = context_descriptor->des1;
    frame_status->ts_valid = !(frame_status->ts_ns == 0xFFFFFFFFU &&
                               frame_status->ts_s == 0xFFFFFFFFU);
    frame_status->desc_used++;
    eth_rx_desc_release(channel, rx_ring);
}

/*
 * eqos_ingress_packet() - receive one frame from DMA channel ch into buf.
 * The frame must fit in one descriptor (FD = LD = 1, len <= EQOS_BUF_SIZE).
 * Returns the length, ETH_PKT_EINVAL (not FD+LD, or frame > blen) or ETH_PKT_ETIMEOUT.
 * RDES status is not judged: read eqos_pkt_last_rx(ch).
 */
int eqos_ingress_packet(int ch, unsigned char buf[], int blen)
{
    if (!eth_ch_valid(ch) || rx_ring[ch].desc == NULL || buf == NULL || blen <= 0)
        return ETH_PKT_EINVAL;

    struct eth_ring *ring = &rx_ring[ch];
    struct eth_rx_frame *status = &last_rx[ch];
    const uint32_t size = (uint32_t)blen;
    const uint32_t fd_ld = EQOS_RDES3_WB_FD | EQOS_RDES3_WB_LD;
    uint32_t idx;
    struct eqos_desc *desc;
    uint32_t rdes3;

    memset(status, 0, sizeof(*status));

    /* 1. Wait for the descriptor at head (OWN = 0); skip stray context descriptors. */
    while (1) {
        idx = ring->head;
        desc = &ring->desc[idx];
        if (!eth_desc_wait_own(desc, pkt_rx_timeout_us, &rdes3))
            return ETH_PKT_ETIMEOUT;
        if ((rdes3 & EQOS_RDES3_WB_CTXT) == 0U)
            break;
        status->desc_dropped++;
        eth_rx_desc_release(ch, ring);
    }

    /* 2. The whole frame must be in this descriptor: FD = 1 and LD = 1. */
    if ((rdes3 & fd_ld) != fd_ld) {
        status->rdes3 = rdes3;
        status->desc_dropped++;
        eth_rx_desc_release(ch, ring);
        return ETH_PKT_EINVAL;
    }

    /* 3. Save the status words before the descriptor is re-armed. */
    const uint32_t len = rdes3 & EQOS_RDES3_WB_PL_MASK;
    status->len       = len;
    status->rdes0     = desc->des0;
    status->rdes1     = desc->des1;
    status->rdes2     = desc->des2;
    status->rdes3     = rdes3;
    status->desc_used = 1U;

    /* 4. Copy what fits in buf. */
    memcpy(buf, ring->buf[idx], (len < size) ? len : size);

    /* 5. Give the descriptor back to the DMA and move head. */
    eth_rx_desc_release(ch, ring);

    /* 6. RX timestamp: context descriptor right after the frame when RDES1.TSA = 1. */
    eth_rx_ts_fetch(ch, ring, status);

    return (len > size) ? ETH_PKT_EINVAL : (int)len;
}

/* ===================== Packet builder ===================== */

/* Frame length (no FCS) that generate_ethernet_packet() will build for pkt:
 * Ethernet header + IP header (0 / 20 / 40) + payload, raised to 60 bytes min. */
uint32_t eth_packet_len(const eth_packet_t *pkt)
{
    uint32_t hdr_len = ETH_TEST_HEADER_SIZE;

    if (pkt->type == ETH_TYPE_IPV4)
        hdr_len += ETH_IPV4_HDR_LEN;
    else if (pkt->type == ETH_TYPE_IPV6)
        hdr_len += ETH_IPV6_HDR_LEN;

    const uint32_t min_payload = ETH_MIN_FRAME_NO_FCS - hdr_len;
    const uint32_t payload_len = (pkt->payload_len < min_payload) ? min_payload : pkt->payload_len;
    return hdr_len + payload_len;
}

/* IPv6 header, 40 bytes, no extension header.
 * ipv6_header points to the first byte of the IPv6 header inside the frame
 * (&buf[14]): ipv6_header[i] is byte i of the IPv6 header. */
static void eth_put_ipv6_header(uint8_t *ipv6_header, const eth_packet_t *pkt,
                                uint32_t payload_len)
{
    ipv6_header[0] = 0x60;                          /* version 6, traffic class [7:4] = 0 */
    ipv6_header[1] = 0x00;                          /* traffic class [3:0], flow label [19:16] */
    ipv6_header[2] = 0x00;                          /* flow label [15:8] */
    ipv6_header[3] = 0x00;                          /* flow label [7:0] */
    ipv6_header[4] = (uint8_t)(payload_len >> 8);   /* payload length, high byte */
    ipv6_header[5] = (uint8_t)payload_len;          /* payload length, low byte */
    ipv6_header[6] = ETH_IP_PROTO_TEST;             /* next header: 253, no L4 header */
    ipv6_header[7] = 64;                            /* hop limit */
    memcpy(&ipv6_header[8],  pkt->src_ip, 16);      /* source address, bytes 8..23 */
    memcpy(&ipv6_header[24], pkt->dst_ip, 16);      /* destination address, bytes 24..39 */
}

/* IPv4 header, 20 bytes, no options.
 * ipv4_header points to the first byte of the IPv4 header inside the frame
 * (&buf[14]): ipv4_header[i] is byte i of the IPv4 header. */
static void eth_put_ipv4_header(uint8_t *ipv4_header, const eth_packet_t *pkt,
                                uint32_t payload_len)
{
    const uint32_t total_length = ETH_IPV4_HDR_LEN + payload_len;   /* header + data */
    uint32_t checksum = 0U;

    ipv4_header[0]  = 0x45;                         /* version 4, IHL 5 (5 x 4 = 20 bytes) */
    ipv4_header[1]  = 0x00;                         /* DSCP / ECN */
    ipv4_header[2]  = (uint8_t)(total_length >> 8); /* total length, high byte */
    ipv4_header[3]  = (uint8_t)total_length;        /* total length, low byte */
    ipv4_header[4]  = 0x00;                         /* identification, high byte */
    ipv4_header[5]  = 0x00;                         /* identification, low byte */
    ipv4_header[6]  = 0x40;                         /* flags: DF = 1, fragment offset [12:8] = 0 */
    ipv4_header[7]  = 0x00;                         /* fragment offset [7:0] = 0 */
    ipv4_header[8]  = 64;                           /* TTL */
    ipv4_header[9]  = ETH_IP_PROTO_TEST;            /* protocol: 253, no L4 header */
    ipv4_header[10] = 0x00;                         /* header checksum, high byte (computed below) */
    ipv4_header[11] = 0x00;                         /* header checksum, low byte */
    memcpy(&ipv4_header[12], pkt->src_ip, 4);       /* source address, bytes 12..15 */
    memcpy(&ipv4_header[16], pkt->dst_ip, 4);       /* destination address, bytes 16..19 */

    /* Header checksum: one's complement of the one's complement sum of the
     * 10 big-endian 16-bit words of the header (checksum field = 0 while summing). */
    for (uint32_t byte_index = 0U; byte_index < ETH_IPV4_HDR_LEN; byte_index += 2U)
        checksum += ((uint32_t)ipv4_header[byte_index] << 8) | ipv4_header[byte_index + 1U];
    while ((checksum >> 16) != 0U)                  /* fold the carries back into 16 bits */
        checksum = (checksum & 0xFFFFU) + (checksum >> 16);
    checksum = ~checksum & 0xFFFFU;
    ipv4_header[10] = (uint8_t)(checksum >> 8);
    ipv4_header[11] = (uint8_t)checksum;
}

/*
 * generate_ethernet_packet() - build the frame described by pkt in buf.
 * pkt->type is the EtherType: 0x0800 adds an IPv4 header, 0x86DD an IPv6
 * header, any other value gives a plain L2 frame. No FCS (added by the MAC).
 * buf must hold eth_packet_len(pkt) bytes: not checked here.
 * Returns the frame length.
 */
int generate_ethernet_packet(uint8_t *buf, const eth_packet_t *pkt)
{
    const uint32_t frame_len = eth_packet_len(pkt);
    uint32_t hdr_len = ETH_TEST_HEADER_SIZE;

    if (pkt->type == ETH_TYPE_IPV4)
        hdr_len += ETH_IPV4_HDR_LEN;
    else if (pkt->type == ETH_TYPE_IPV6)
        hdr_len += ETH_IPV6_HDR_LEN;

    const uint32_t payload_len = frame_len - hdr_len;

    /* L2: DA | SA | EtherType */
    memcpy(&buf[0], pkt->dest_mac, ETH_TEST_MAC_SIZE);
    memcpy(&buf[ETH_TEST_MAC_SIZE], pkt->src_mac, ETH_TEST_MAC_SIZE);
    buf[12] = (uint8_t)(pkt->type >> 8);
    buf[13] = (uint8_t)pkt->type;

    /* L3 header (if any) */
    if (pkt->type == ETH_TYPE_IPV4)
        eth_put_ipv4_header(&buf[ETH_TEST_HEADER_SIZE], pkt, payload_len);
    else if (pkt->type == ETH_TYPE_IPV6)
        eth_put_ipv6_header(&buf[ETH_TEST_HEADER_SIZE], pkt, payload_len);

    /* Payload: pattern, pattern + 1, ... */
    for (uint32_t i = 0U; i < payload_len; i++)
        buf[hdr_len + i] = (uint8_t)(pkt->pattern + i);

    ETH_PRINTF_L3("Frame %lu bytes: DA %02X:%02X:%02X:%02X:%02X:%02X | SA %02X:%02X:%02X:%02X:%02X:%02X | EtherType 0x%04X | header %lu + payload %lu bytes\r\n",
                  (unsigned long)frame_len,
                  buf[0], buf[1], buf[2], buf[3], buf[4], buf[5],
                  buf[6], buf[7], buf[8], buf[9], buf[10], buf[11],
                  pkt->type, (unsigned long)hdr_len, (unsigned long)payload_len);
    ETH_PRINTF_L2("Ethernet packet generated successfully.\r\n");
    return (int)frame_len;
}

int compare_packets(unsigned char *received, int received_len, unsigned char *sent, int sent_len)
{
    int mismatches = 0;

    if (received_len != sent_len) {
        eth_printf("Error length: Sent: %d | Received: %d\r\n", sent_len, received_len);
        return 0;
    }
    ETH_PRINTF_L3("Received_len: %d\r\n", received_len);
    // comparisons of tx/rx data byte by byte
    for (int i = 0; i < received_len; i++) {
        if (received[i] != sent[i]) {
            eth_printf("Error packet byte %d: Sent: %x | Received: %x\r\n", i, sent[i], received[i]);
            mismatches++;
        }
    }
    if (mismatches != 0)
        return 0;

    ETH_PRINTF_L3("Packets match successfully.\r\n");
    eth_printf(".");
    return 1;
}

/* DMA reads TX from here (zero copy): static, not on the 1 KB stack */
static unsigned char txbuff[ETH_TEST_TRAFFIC_MAX_BUFFER] __attribute__((aligned(32)));
static unsigned char rxbuff[ETH_TEST_TRAFFIC_MAX_BUFFER] __attribute__((aligned(32)));

uint16_t eth_qos_test_traffic(int ch, uint16_t pkt_cnt, const eth_packet_t *pkt)
{
    uint16_t status = 0;
    uint16_t i = 0;
    int frame_len, tx_len, rx_len = 0;

    if (eth_packet_len(pkt) > ETH_TEST_TRAFFIC_MAX_BUFFER) {
        eth_printf("Frame %lu bytes > %u (1 descriptor)\r\n",
                   (unsigned long)eth_packet_len(pkt), (unsigned)ETH_TEST_TRAFFIC_MAX_BUFFER);
        return 0;
    }
    frame_len = generate_ethernet_packet(txbuff, pkt);
    ETH_PRINTF_L2("Start Egress and Ingress packet(s): %u\r\n", pkt_cnt);

    for (i = 0; i < pkt_cnt; i++) {
        status = 0;
        tx_len = eqos_egress_packet(ch, txbuff, frame_len);
        if (tx_len != frame_len) {
            eth_printf("TX frame %u: ret %d\r\n", i, tx_len);
            break;
        }
        rx_len = eqos_ingress_packet(ch, rxbuff, sizeof(rxbuff));
        if (rx_len < 0) {
            eth_printf("RX frame %u: ret %d\r\n", i, rx_len);
            break;
        }
        if (!compare_packets(rxbuff, rx_len, txbuff, tx_len))
            break;
        status = 1;
    }
    eth_printf("\r\n");
    ETH_PRINTF_L2("Traffic test finished: %u of %u frame(s) OK\r\n", i, pkt_cnt);
    return status;
}
