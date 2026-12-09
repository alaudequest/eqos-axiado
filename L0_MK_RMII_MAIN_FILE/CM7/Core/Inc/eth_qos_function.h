#ifndef ETH_QOS_FUNCTION_H
#define ETH_QOS_FUNCTION_H

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../baremetal/eqos.h"
#include "../../baremetal/eqos_hw.h"
#include "eth_functions_utils.h"

/* Test ID of the do_test_1() flow (eth_run_test_ops_1) */
#define TEST_QOS_LB_TRAFFIC    1

/* Print levels: L1 always, L2 / L3 when ETH_QOS_PRINT_LEVEL >= 2 / 3 */
#ifndef ETH_QOS_PRINT_LEVEL
#define ETH_QOS_PRINT_LEVEL    2
#endif
#define eth_printf(...)        printf(__VA_ARGS__)
#define ETH_PRINTF_L1(...)     printf(__VA_ARGS__)
#define ETH_PRINTF_L2(...)     do { if (ETH_QOS_PRINT_LEVEL >= 2) printf(__VA_ARGS__); } while (0)
#define ETH_PRINTF_L3(...)     do { if (ETH_QOS_PRINT_LEVEL >= 3) printf(__VA_ARGS__); } while (0)

#define ETH_TYPE_IPV4          0x0800U
#define ETH_TYPE_IPV6          0x86DDU
#define ETH_MIN_FRAME_NO_FCS   60U      /* 64 - FCS: shorter frames are padded by the MAC */
#define ETH_IPV4_HDR_LEN       20U
#define ETH_IPV6_HDR_LEN       40U
#define ETH_IP_PROTO_TEST      253U     /* RFC 3692 experimental: no L4 header follows */

#define ETH_TEST_MAC_SIZE              6U
#define ETH_TEST_HEADER_SIZE           14U      /* DA + SA + EtherType */
#define ETH_TEST_ETHER_TYPE            0x88B5U  /* IEEE local experimental: L2 only */
#define ETH_TEST_TRAFFIC_SIZE          64U      /* payload bytes */
#define ETH_TEST_TEST_TRAFFIC_PATTERN  0xAAU
#define ETH_TEST_TRAFFIC_MAX_BUFFER    EQOS_BUF_SIZE  /* 1 RX descriptor = 1 buffer */

typedef struct eth_packet {
    uint16_t type;             /* EtherType: 0x0800 IPv4, 0x86DD IPv6, other = L2 only */
    uint8_t  dest_mac[6];      /* DA */
    uint8_t  src_mac[6];       /* SA */
    uint8_t  src_ip[16];       /* IPv4: first 4 bytes used */
    uint8_t  dst_ip[16];       /* IPv4: first 4 bytes used */
    uint16_t payload_len;      /* bytes after the headers (raised to reach 60 B frame) */
    uint8_t  pattern;          /* payload byte i = pattern + i */
} eth_packet_t;

/* L2 frame, DA = ETH_TEST_SRC_MAC (MAC_Address0), SA 02:BB:BB:BB:BB:BB (eth_qos_function.c) */
extern const eth_packet_t eth_packet_default;

/* Bind the ring state of DMA channel ch. Rings, buffers and DMA start are
 * programmed by mac_init_100m() / mac_start() BEFORE this call; heads start at 0. */
int eqos_pkt_ring_init(int ch, struct eqos_desc *tx_desc, uint32_t tx_count,
                       struct eqos_desc *rx_desc, uint32_t rx_count,
                       uint8_t rx_buf[][EQOS_BUF_SIZE]);

/* Send one frame from buf (zero copy) in ONE descriptor, len <= 16383.
 * Returns len, ETH_PKT_EINVAL or ETH_PKT_ETIMEOUT. Status: eqos_pkt_last_tx(ch). */
int eqos_egress_packet(int ch, const unsigned char buf[], int len);

/* Receive one frame that fits in ONE descriptor (FD = LD = 1).
 * Returns the length, ETH_PKT_EINVAL or ETH_PKT_ETIMEOUT. Status: eqos_pkt_last_rx(ch). */
int eqos_ingress_packet(int ch, unsigned char buf[], int blen);

/* Copy of the status of the last eqos_egress_packet() / eqos_ingress_packet()
 * on channel ch (all 0 for an invalid ch). */
struct eth_tx_frame eqos_pkt_last_tx(int ch);
struct eth_rx_frame eqos_pkt_last_rx(int ch);

uint32_t eth_packet_len(const eth_packet_t *pkt);
int generate_ethernet_packet(uint8_t *buf, const eth_packet_t *pkt);
/* 1: same length and same bytes, 0: different */
int compare_packets(unsigned char *received, int received_len, unsigned char *sent, int sent_len);
/* Send pkt_cnt copies of pkt on ch, receive and compare each one.
 * Returns 1: all frames match, 0: a frame failed. */
uint16_t eth_qos_test_traffic(int ch, uint16_t pkt_cnt, const eth_packet_t *pkt);

#endif /* ETH_QOS_FUNCTION_H */
