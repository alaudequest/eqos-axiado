#ifndef ETH_FUNCTIONS_UTILS_H
#define ETH_FUNCTIONS_UTILS_H

#include "../../baremetal/eqos.h"
#include "lan8742.h"

#define ETH_TEST_FRAME_MIN_SIZE 20U
#define ETH_TEST_FRAME_MAX_SIZE 16383U /* max frame with MACCR.WD/JD=1 (watchdog test). */
#define ETH_TEST_VLAN_FRAME_MAX_SIZE 9018U /* 18-byte header + 9000-byte payload. */

/* Size includes the Ethernet header, excludes FCS/padding/preamble.
 * Repeat payload_pattern to fill the requested size. Return size on success,
 * zero on invalid arguments; invalid requests leave the buffer untouched.
 * Construction does not configure MAC jumbo support or RX buffers. */
uint32_t eth_construct_frame(uint8_t *buffer, size_t capacity,
                             uint32_t size, const uint8_t dest_mac[6],
                             const uint8_t src_mac[6], uint16_t ether_type,
                             const uint8_t *payload_pattern, size_t pattern_size);

/* Single 802.1Q tag (TPID 0x8100). Size includes the 18-byte header,
 * excludes generated FCS/padding. VID 0..4094, PCP 0..7, DEI 0..1.
 * Returns size, or zero without modifying buffer on invalid arguments.
 * Input arrays must not overlap the output buffer. */
uint32_t eth_construct_vlan_frame(uint8_t *buffer, size_t capacity,
                                  uint32_t size, const uint8_t dest_mac[6],
                                  const uint8_t src_mac[6], uint16_t ether_type,
                                  uint16_t vlan_id, uint8_t pcp, uint8_t dei,
                                  const uint8_t *payload_pattern, size_t pattern_size);

void eth_mac_init();
/* Print HWF1 selected fields and all HWF2 fields; requires ETH clocks and UART. */
void eth_print_hw_features(void);
void eth_dma_init();
void eth_mtl_init();
void eth_test_enable_promiscuous(struct eqos_cfg* eth);
/* Call after LAN8742_Init and before configuring the MAC. */
int32_t eth_test_enable_phy_loopback(struct eqos_dev *eth, lan8742_Object_t *phy);

/* Enable ARP offload for DUT_IP_ADDR; call before TE/RE and keep ARPEN set. */
void eth_test_enable_arp_offload(void);
/* DMA normal descriptor, 4 x 32-bit words (16 bytes). Shared by main.c,
 * eth_functions.c and the test cases. volatile prevents compiler-cached status
 * reads; it is NOT cache coherency (D-cache stays disabled). */
struct eqos_desc {
    volatile uint32_t des0, des1, des2, des3;
};

/* Result of eth_rx_frame_receive(): status words come from the LD descriptor. */
struct eth_rx_frame {
    uint32_t len;           /* total length from LD PL (after CST/ACS stripping) */
    uint32_t rdes0;         /* LD RDES0: VLAN tags (IVT/OVT), valid when RDES3.RS0V=1 */
    uint32_t rdes1;         /* LD RDES1: IP/checksum status */
    uint32_t rdes2;         /* LD RDES2: valid only when RDES3.RS2V=1 */
    uint32_t rdes3;         /* LD RDES3: ES, GP, CE, RWT, OE, LT, PL */
    uint32_t desc_used;     /* data descriptors consumed by this frame */
    uint32_t desc_dropped;  /* stray/truncated descriptors discarded */
    /* Filled only by eth_rx_frame_receive_timestamp(): */
    bool ts_valid;          /* RX timestamp read: LD RDES1.TSA=1 and context desc */
    uint32_t ts_ns;         /* context RDES0: nanoseconds (TSCTRLSSR=1) */
    uint32_t ts_s;          /* context RDES1: seconds */
};

/* Receive one frame of any size into out[]. Returns EQOS_OK (check info->rdes3
 * for errors), EQOS_ETIMEDOUT (no frame started), or EQOS_EIO (frame stalled
 * mid-way). first_timeout_us = 0 polls once without waiting.
 * See the comment above the definition in eth_functions.c for the sequence. */
int eth_rx_frame_receive(struct eqos_dev *eth, struct eqos_desc *rx_desc,
                         uint8_t rx_buf[][EQOS_BUF_SIZE],
                         uint8_t *out, size_t out_size,
                         uint32_t first_timeout_us, struct eth_rx_frame *info);

/* Result of eth_tx_frame_send(): status is the LD descriptor write-back. */
struct eth_tx_frame {
    uint32_t tdes3;      /* LD TDES3 write-back: ES, JT, FF, LoC, NC, LC, EC, UF, IHE */
    uint32_t desc_used;  /* descriptors used for this frame (context included) */
    uint32_t ctx_tdes3;  /* context descriptor TDES3 write-back, 0 = no context */
    /* Filled by eth_tx_frame_send_timestamp(), and by eth_egress_packet*() when TDES3.TTSS=1: */
    bool ts_valid;       /* TX timestamp read: TDES3.TTSS=1 */
    uint32_t ts_ns;      /* TDES0 write-back: nanoseconds (TSCTRLSSR=1) */
    uint32_t ts_s;       /* TDES1 write-back: seconds */
};

/* Send one frame of any size directly from frame[] (zero copy) and wait for
 * completion. piece_max = 0 uses the 16383-byte maximum; fd_ctrl is ORed into
 * the first descriptor (CPC, SAIC, CIC). Returns EQOS_OK (check info->tdes3)
 * or EQOS_ETIMEDOUT. See the comment above the definition in eth_functions.c. */
int eth_tx_frame_send(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                      const uint8_t *frame, uint32_t len, uint32_t piece_max,
                      uint32_t fd_ctrl, uint32_t timeout_us,
                      struct eth_tx_frame *info);

/* Same as eth_rx_frame_receive(), then the RX timestamp (context descriptor)
 * when LD RDES1.TSA=1 -> info->ts_*. Caller has enabled TSENA and TSENALL. */
int eth_rx_frame_receive_timestamp(struct eqos_dev *eth, struct eqos_desc *rx_desc,
                                   uint8_t rx_buf[][EQOS_BUF_SIZE],
                                   uint8_t *out, size_t out_size,
                                   uint32_t first_timeout_us, struct eth_rx_frame *info);

/* Send one frame (one descriptor, len <= 16383) with TDES2.TTSE=1; TX timestamp
 * in info->ts_* when TDES3.TTSS=1. Caller has enabled TSENA. */
int eth_tx_frame_send_timestamp(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                const uint8_t *frame, uint32_t len, uint32_t timeout_us,
                                struct eth_tx_frame *info);

/* ===================== B0-style packet TX / RX (per DMA channel) ===================== */

#define ETH_MAX_CH                  8U        /* DMA channels supported by the ring table */
#define ETH_PKT_DEFAULT_TIMEOUT_US  100000U   /* until eth_pkt_set_timeout() is called */

/* Return codes of eth_egress_packet*() / eth_ingress_packet() (>= 0 = length). */
#define ETH_PKT_ETIMEOUT  (-1)  /* TX not completed / RX no frame started */
#define ETH_PKT_EINVAL    (-2)  /* bad argument, channel not initialized, RX frame > blen */
#define ETH_PKT_ESTALL    (-3)  /* RX frame started but stopped part-way */

/* One frame for eth_egress_packet_ex(): optional context descriptor, then ONE
 * normal descriptor (FD+LD) with buffer 1 and optional buffer 2. */
struct eth_tx_req {
    bool ctx_valid;              /* true: context descriptor in the slot before */
    uint32_t ctx_tdes[3];        /* context TDES0..TDES2 (TDES2 [13:0] = MSS ...) */
    uint32_t ctx_tdes3;          /* context TDES3 (TCMSSV, OSTC, VLTV, VT ...);
                                  * OWN and CTXT are set by the function */
    const uint8_t *buf1;         /* required, 1..16383 bytes */
    uint32_t len1;
    const uint8_t *buf2;         /* optional (NULL with len2 = 0), 0..16383 bytes */
    uint32_t len2;
    uint32_t fd_tdes2;           /* only IOC [31], TTSE [30], VTIR [15:14] are used */
    uint32_t fd_tdes3;           /* only [27:16] are used: CPC, SAIC, THL, TSE, CIC */
    uint32_t tdes3_len;          /* 0: FL = len1 + len2. Else written to TDES3 [17:0]
                                  * as is (TSO: TPL). */
};

/* Bind the software state of one DMA channel. Rings, buffers, RBSZ and DMA
 * start are programmed by the caller (main.c for CH0) BEFORE this call; heads
 * start at 0, so call it before any traffic on that channel. */
int eth_pkt_ring_init(int ch, struct eqos_desc *tx_desc, uint32_t tx_count,
                      struct eqos_desc *rx_desc, uint32_t rx_count,
                      uint8_t rx_buf[][EQOS_BUF_SIZE]);

/* TX: wait for completion of the frame; tx_us = 0: pipelined, egress returns
 * once the frame is queued (no status, end the burst with eth_egress_flush()).
 * RX: wait for the first descriptor; rx_us = 0: check once, no wait. */
void eth_pkt_set_timeout(uint32_t tx_us, uint32_t rx_us);

/* Wait until DMA has released every TX descriptor of channel ch. */
int eth_egress_flush(int ch, uint32_t timeout_us);

/* Send one frame from buf[] (zero copy) on DMA channel ch and wait until it is
 * sent. len <= 32766 (buffer 1 + buffer 2). Returns len or ETH_PKT_E*.
 * TDES3 status is not judged: read eth_pkt_last_tx(ch)->tdes3. */
int eth_egress_packet(int ch, const unsigned char buf[], int len);

/* Same with full control: context descriptor, buffer 2, FD control bits. */
int eth_egress_packet_ex(int ch, const struct eth_tx_req *req);

/* Receive one frame from DMA channel ch into buf[]. Returns the frame length
 * or ETH_PKT_E*. RDES status is not judged: read eth_pkt_last_rx(ch). */
int eth_ingress_packet(int ch, unsigned char buf[], int blen);

/* Status of the last call on channel ch, NULL for an invalid channel. */
const struct eth_tx_frame *eth_pkt_last_tx(int ch);
const struct eth_rx_frame *eth_pkt_last_rx(int ch);

/* Read-modify-write one register: (old & ~clear_mask) | set_mask, one write,
 * one readback; compare only the touched bits and print the result.
 * Returns true if the readback matches. */
bool eth_reg_update(const char *name, uint32_t addr,
                    uint32_t clear_mask, uint32_t set_mask);

/* Usage: ETH_REG_UPDATE(EQOS_MAC_BASE, EQOS_MAC_CONFIGURATION, clr, set)
 * prints "EQOS_MAC_CONFIGURATION [0x40028000]: old=... write=... readback=... OK" */
#define ETH_REG_UPDATE(base, offset, clear_mask, set_mask) \
    eth_reg_update(#offset, (base) + (offset), (clear_mask), (set_mask))
/* VLAN ID filter test (ID 4): MAC loopback, VID = VLAN_FILTER_TX_VID, filter VID 100.
 * Call after mac_start(). Returns failure count, -1 on setup error. */
int eth_test_vlan_filter(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                         struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* Drop Non TCP/UDP test (ID 5): MAC loopback, DNTU_TEST_PROTOCOL / DNTU_TEST_ENABLE.
 * Call after mac_start(). Returns failure count, -1 on setup error. */
int eth_test_drop_non_tcp_udp(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                              struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MAC RX CRC error test (ID 6): MAC loopback, bad FCS sent with TDES3.CPC, FEP=0.
 * Call after mac_start(). Returns failure count, -1 on setup error. */
int eth_test_mac_rx_crc_error(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                              struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* QinQ test (ID 48): MAC loopback, MAC_VLAN_Incl / MAC_Inner_VLAN_Incl + TX context
 * descriptor (VT, IVT, IVTIR), cases A-E. Call after mac_start(). Returns failure count,
 * -1 on setup error. */
int eth_test_mac_vir_qinq(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                          struct eqos_desc *rx_desc, uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* SARC[30:28] test: MAC loopback, cases 010/011/110/111, checks RX SA.
 * Call after TE/RE and DMA ST/SR are started. Returns failure count, -1 on setup error. */
int eth_test_mac_ctrl_sarc(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                           struct eqos_desc *rx_desc,
                           uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* GPSLCE test: GPSL=3000, MAC loopback, 3000 B (GP=0) and 3001 B (GP=1) on wire.
 * Call after TE/RE and DMA ST/SR are started. Returns failure count, -1 on setup error. */
int eth_test_mac_ctrl_gpslce(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                             struct eqos_desc *rx_desc,
                             uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MACECR USP test: PHY loopback, SPEN=1, unicast Slow Protocol frame with
 * USP=0 (LT=type) and USP=1 (LT=OAM). Returns failure count, -1 on setup error. */
int eth_test_mac_ecr_usp(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                         struct eqos_desc *rx_desc,
                         uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MACPFR HUC test: MAC loopback, unicast DA via hash table only; hash hit
 * (received, HF=1) and miss (dropped). Returns failure count, -1 on setup error. */
int eth_test_mac_pfr_hash_uc(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                             struct eqos_desc *rx_desc,
                             uint8_t rx_buf[][EQOS_BUF_SIZE]);

/* MAC_Watchdog_Timeout test: MAC loopback, PWE=1 with WTO=1 (3 KB) and WTO=9 (11 KB),
 * one frame below and one above each limit. Returns failure count, -1 on setup error. */
int eth_test_mac_wtr_watchdog(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                              struct eqos_desc *rx_desc,
                              uint8_t rx_buf[][EQOS_BUF_SIZE]);

/* MAC_Q0_Tx_Flow_Ctrl pause test: MAC loopback, FCB_BPA pause frame with
 * PT=0xFFFF and 0x0100, pause time from MAC RX/TX timestamps. Returns failure count. */
int eth_test_mac_txfc_pause_timestamp(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                      struct eqos_desc *rx_desc,
                                      uint8_t rx_buf[][EQOS_BUF_SIZE]);

/* Same pause test, pause time from the CPU cycle counter (DWT->CYCCNT) and the
 * basic RX/TX frame functions. Returns failure count. */
int eth_test_mac_txfc_pause(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                            struct eqos_desc *rx_desc,
                            uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MACVTR double VLAN tests, MAC loopback. Return failure count, -1 on setup error.
 * OUTER: outer S-VLAN filter (ERIVLT=0), VID mismatch, ERSVLM=0 type mismatch.
 * INNER: inner C-VLAN filter (ERIVLT=1), VID match / mismatch.
 * STRIP: inner tag strip (EIVLS=11), RS0V and RDES0 IVT/OVT. */
int eth_test_mac_vtr_dvlan_outer(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                 struct eqos_desc *rx_desc,
                                 uint8_t rx_buf[][EQOS_BUF_SIZE]);
int eth_test_mac_vtr_dvlan_inner(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                 struct eqos_desc *rx_desc,
                                 uint8_t rx_buf[][EQOS_BUF_SIZE]);
int eth_test_mac_vtr_dvlan_strip(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                                 struct eqos_desc *rx_desc,
                                 uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MAC_Interrupt_Status MMCTXIS test: MAC loopback, counters preset near half,
 * TXGPKTIS set; logs whether reading MMC_Tx_Interrupt or Tx_Packet_Count_Good
 * clears it. Returns failure count, -1 on setup error. */
int eth_test_mac_isr_mmc_tx(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                            struct eqos_desc *rx_desc,
                            uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MTL_RxQ0 overflow test: MAC loopback, frames sent without reading RX; ring fits
 * (no overflow) and ring + FIFO overflow, drained in order, then recovery frame.
 * Returns failure count, -1 on setup error. */
int eth_test_mtl_rxq0_overflow(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                               struct eqos_desc *rx_desc,
                               uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* DMA CH0 packet TX/RX test (ID 31): MAC loopback, eth_egress_packet(_ex) / eth_ingress_packet
 * on CH0, one / two buffers, context descriptor, API guards. Returns failure count, -1 on setup error. */
int eth_test_dma_ch0_pkt_txrx(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                              struct eqos_desc *rx_desc,
                              uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* MAC PTP offload test (ID 49): MAC_PTO_Control, Table 8-11 cases B2, B1, A1, B3.
 * Returns failure count, -1 on setup error. */
int eth_test_ptp_offload(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                         struct eqos_desc *rx_desc,
                         uint8_t rx_buf[][EQOS_BUF_SIZE]);
/* System time correction test (ID 50): TSINIT, coarse add/subtract (TSUPDT), fine Addend
 * rate change, databook 18.12.3 fine correction with target time, coarse update rate.
 * No packets. Returns failure count, -1 on setup error. */
int eth_test_ts_correction(struct eqos_dev *eth, struct eqos_desc *tx_desc,
                           struct eqos_desc *rx_desc,
                           uint8_t rx_buf[][EQOS_BUF_SIZE]);

/* 64-bit hash table index of a MAC address: CRC-32 (Ethernet polynomial) of
 * the 6 address bytes, then the upper 6 bits of the bit-reversed CRC.
 * Index 0..31 -> ETH_MACHT0R bit idx, 32..63 -> ETH_MACHT1R bit idx-32. */
uint32_t eth_mac_hash_index(const uint8_t addr[6]);
// /* MAC control smoke-test flow selected by ACTIVE_TEST. */
// uint32_t eth_mac_ctrl_configure(uint32_t control);
// void eth_mac_ctrl_test_run(struct eqos_dev *eth, struct eqos_desc *tx_desc,
//                            struct eqos_desc *rx_desc,
//                            uint8_t tx_buf[][EQOS_BUF_SIZE],
//                            uint8_t rx_buf[][EQOS_BUF_SIZE],
//                            uint8_t *frame, uint32_t *frame_len);
void eth_dump_rx_status(uint32_t rdes2,
                        uint32_t rdes3);

/* === Test entry (src/L0_MK_RMII_MAIN_FILE.c) === */
extern int eth_run_test_ops;
int do_test(void);

/* Board MAC address (MAC_Address0), written to eth.cfg.mac_addr by eth_reset_mac() */
#define ETH_TEST_SRC_MAC  {0x00, 0x80, 0xE1, 0x00, 0x00, 0x00}

/* === Software state and DMA rings (eth_functions.c), passed to the test cases === */
extern struct eqos_dev eth;
extern struct eqos_desc tx_desc[EQOS_TX_DESC_COUNT];
extern struct eqos_desc rx_desc[EQOS_RX_DESC_COUNT];
extern uint8_t rx_buf[EQOS_RX_DESC_COUNT][EQOS_BUF_SIZE];

/* === Platform (includes/eth_function_stm32.c) === */
uint32_t eth_csr_clock_hz(void);	/* MAC CSR clock (HCLK): MAC_1US_Tic_Counter, MDIO CR */

/* === Bring-up steps (eth_functions.c), called by eth_rmii_mac_lb() === */
uint8_t eth_reset_mac(struct eqos_dev *eth);	/* 1: OK, 0: SWR timeout */
void mac_init_100m(struct eqos_dev *eth);
void init_mac_internal_lb(struct eqos_dev *eth);
void mac_start(struct eqos_dev *eth);

#endif
