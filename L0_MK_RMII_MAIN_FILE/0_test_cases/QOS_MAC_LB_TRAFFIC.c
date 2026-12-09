/*
 * QOS MAC loopback traffic test (eth_run_test_ops_1 = TEST_QOS_LB_TRAFFIC).
 * MAC loopback (MAC_Configuration.LM = 1), DMA CH0, one descriptor per frame:
 * eth_qos_test_traffic() sends QLB_FRAMES frames with eqos_egress_packet(),
 * receives each one with eqos_ingress_packet() and compares it byte by byte.
 *   A: L2 frame,   EtherType 0x88B5, 64-byte payload
 *   B: IPv4 frame, EtherType 0x0800, 20-byte header + 64-byte payload
 *   C: IPv6 frame, EtherType 0x86DD, 40-byte header + 64-byte payload
 * Call after mac_start() and eqos_pkt_ring_init(0). Returns failure count.
 */
#define QLB_FRAMES  10U

static int qlb_run(const char *name, const eth_packet_t *pkt)
{
    const uint16_t ok = eth_qos_test_traffic(0, QLB_FRAMES, pkt);

    printf("%s: %s\r\n", name, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

int eth_test_qos_lb_traffic(void)
{
    eth_packet_t pkt = eth_packet_default;
    int failures = 0;

    failures += qlb_run("A: L2", &pkt);

    pkt.type = ETH_TYPE_IPV4;
    memcpy(pkt.src_ip, (const uint8_t[4]){192, 168, 1, 10}, 4);
    memcpy(pkt.dst_ip, (const uint8_t[4]){192, 168, 1, 20}, 4);
    failures += qlb_run("B: IPv4", &pkt);

    pkt.type = ETH_TYPE_IPV6;
    memcpy(pkt.src_ip, (const uint8_t[16]){0xFD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01}, 16);
    memcpy(pkt.dst_ip, (const uint8_t[16]){0xFD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02}, 16);
    failures += qlb_run("C: IPv6", &pkt);

    return failures;
}
