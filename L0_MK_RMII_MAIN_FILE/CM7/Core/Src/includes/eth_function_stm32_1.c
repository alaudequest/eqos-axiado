#include <stdio.h>
#include <stdint.h>
#include "main.h"
#include "../../../baremetal/eqos.h"
#include "../../../baremetal/eqos_hw.h"
#include "eth_functions_utils.h"
#include "eth_qos_function.h"
#include "eth_function_stm32.h"
#include "eth_function_stm32_1.h"

/* Test files of the do_test_1() flow: compiled through this file only */
#include "../../../../0_test_cases/QOS_MAC_LB_TRAFFIC.c"

/**
 * RMII[mac_idx] MAC loopback test, new packet API (eqos_egress_packet /
 * eqos_ingress_packet, one descriptor per frame), selected by eth_run_test_ops_1:
 *   eth_stm32_init()        STM32 bring-up (shared with eth_rmii_mac_lb())
 *   eth_reset_mac()         software state eth, DMA_Mode.SWR, MAC_1US_Tic_Counter, MDIO CR
 *   mac_init_100m()         DMA, rings, MTL, MAC_Address0, MAC_Configuration (DMA stopped)
 *   init_mac_internal_lb()  MAC_Configuration.LM = 1
 *   mac_start()             DMA ST / SR, then MAC TE / RE
 *   eqos_pkt_ring_init(0)   ring state of eth_qos_function.c, heads = 0
 *   eth_test_xxx()          failure count
 * Return 1: PASS, 0: FAIL
 */
uint16_t eth_rmii_mac_lb_1(uint8_t mac_idx)
{
	int test_result = -1;

	printf("======== RMII[%d] - START TEST_1 %d ========\r\n", mac_idx, eth_run_test_ops_1);

	if (eth_stm32_init(mac_idx) == 1 && eth_reset_mac(&eth) == 1) {
		mac_init_100m(&eth);
		init_mac_internal_lb(&eth);
		mac_start(&eth);
		eqos_pkt_ring_init(0, tx_desc, EQOS_TX_DESC_COUNT, rx_desc, EQOS_RX_DESC_COUNT, rx_buf);
		// Run Eth MAC loopback test
		if (eth_run_test_ops_1 == TEST_QOS_LB_TRAFFIC) {
			test_result = eth_test_qos_lb_traffic();
		} else {
			printf("Test %d is not in this build\r\n", eth_run_test_ops_1);
		}
	}

	printf("======== RMII[%d] - END TEST_1 %d (%d failure(s)) ========\r\n", mac_idx, eth_run_test_ops_1, test_result);
	return (test_result == 0) ? 1 : 0;
}
