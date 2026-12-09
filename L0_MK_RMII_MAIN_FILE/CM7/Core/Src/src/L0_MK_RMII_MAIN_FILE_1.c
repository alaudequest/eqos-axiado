#include <stdio.h>
#include <stdint.h>
#include "eth_qos_function.h"
#include "../includes/eth_function_stm32_1.h"
/**
 * Test of the do_test_1() flow: a TEST_* ID of eth_qos_function.h
 * All cases run in MAC loopback (MAC_Configuration.LM = 1), 100M full duplex.
 *  1: TEST_QOS_LB_TRAFFIC  - eqos_egress_packet / eqos_ingress_packet, compare, L2 / IPv4 / IPv6
 */
int eth_run_test_ops_1 = TEST_QOS_LB_TRAFFIC;

/* Called by main() after the board init, and again on each USER button press */
int do_test_1(void)
{
    uint8_t mac_idx = 0, test_result;
    printf("RMII[%d] MAC Loopback Test_1\r\n", mac_idx);
    test_result = eth_rmii_mac_lb_1(mac_idx);

    if (test_result == 1) {
      printf("======== PASS ========\r\n");
    } else {
      printf("======== FAIL ========\r\n");
    }
    return test_result;
}
