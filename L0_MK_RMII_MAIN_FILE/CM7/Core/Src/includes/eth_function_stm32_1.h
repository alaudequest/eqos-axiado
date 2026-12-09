#ifndef ETH_FUNCTION_STM32_1_H
#define ETH_FUNCTION_STM32_1_H

#include <stdint.h>

/* do_test_1() flow: STM32 init, EQoS bring-up, eqos_pkt_ring_init(0), then the
 * test chosen by eth_run_test_ops_1. Return 1: PASS, 0: FAIL */
uint16_t eth_rmii_mac_lb_1(uint8_t mac_idx);

/* === Test entry (src/L0_MK_RMII_MAIN_FILE_1.c) === */
extern int eth_run_test_ops_1;
int do_test_1(void);

#endif /* ETH_FUNCTION_STM32_1_H */
