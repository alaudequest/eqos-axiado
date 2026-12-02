Below are the missing PTP timestamp rows, using the same columns as the PDF test plan. I grouped them into five tables, one per feature, all to sit under a new "MAC Timestamp (IEEE 1588)" heading.

- **No column:** the PDF numbering has gaps, so the rows are numbered TS-01 … TS-28 for you to renumber when you add them.
- **Test on stm32h7 column:** left blank, because nothing has been run yet.
- **Notes for your chip:** the Note column marks what doesn't apply (flexible PPS) and what you need to confirm (one-step timestamping).
- **Sources:** bit positions are from the Reference Manual; the packet-selection rules are from databook Table 8-8 and the one-step rules from Table 8-13.

### System Time (initialize / update / correction)

| No | Test Name | Test Description | Bit Enable | Status check | Test on stm32h7 | Priority [L\|M\|H] | Note |
|---|---|---|---|---|---|---|---|
| TS-01 | SGMII_MAC_TS_SYSTIME_INIT | Initialize the system time with the value in the Update registers. →System time counts up from the loaded value. | MAC_Timestamp_Control.TSENA[0] = 1<br>MAC_Sub_Second_Increment.SSINC[23:16]<br>MAC_System_Time_Seconds_Update / _Nanoseconds_Update = init value<br>MAC_Timestamp_Control.TSINIT[2] = 1 | MAC_Timestamp_Control.TSINIT[2] = 0 (self-clear)<br>MAC_System_Time_Seconds / _Nanoseconds = init + elapsed | | H | Flow: TIMESTAMP_CORRECTION.md |
| TS-02 | SGMII_MAC_TS_SUB_SECOND_INCREMENT | System time rate follows SSINC (and SNSINC). Measure 1 s with an independent timer. →Elapsed system time = 1 s. | MAC_Sub_Second_Increment.SSINC[23:16], SNSINC[15:8] | Δ MAC_System_Time ≈ 1 s (within PTP clock tolerance)<br>SSINC × 2 → 2 s | | H | PTP clock = HCLK on STM32H7 |
| TS-03 | SGMII_MAC_TS_COARSE_UPDATE_ADD | Coarse correction: add an offset to the system time, including ns → seconds carry. | MAC_System_Time_Nanoseconds_Update.ADDSUB[31] = 0<br>MAC_Timestamp_Control.TSUPDT[3] = 1 | TSUPDT[3] = 0 (self-clear)<br>T1 − T0 ≈ offset | | H | Flow: TIMESTAMP_CORRECTION.md |
| TS-04 | SGMII_MAC_TS_COARSE_UPDATE_SUB | Coarse correction: subtract an offset (complement: TSS = 2³² − s, TSSS = 10⁹ − ns). Cases: borrow, no borrow, whole seconds (TSSS = 0x3B9ACA00). | MAC_System_Time_Nanoseconds_Update.ADDSUB[31] = 1<br>MAC_Timestamp_Control.TSUPDT[3] = 1 | TSUPDT[3] = 0<br>T0 − T1 ≈ offset | | H | |
| TS-05 | SGMII_MAC_TS_FINE_UPDATE_ADDEND | Fine correction: the system time advances on addend-accumulator overflow. Change the addend by +0.1 %. →System time runs 0.1 % faster, no jump. | MAC_Timestamp_Control.TSCFUPDT[1] = 1<br>MAC_Timestamp_Addend<br>MAC_Timestamp_Control.TSADDREG[5] = 1 | TSADDREG[5] = 0 (self-clear)<br>System time rate tracks the addend | | H | Addend < 2³² → tick < PTP clock |
| TS-06 | SGMII_MAC_TS_DIGITAL_ROLLOVER | Nanoseconds roll over at 999 999 999 → seconds + 1. | MAC_Timestamp_Control.TSCTRLSSR[9] = 1 | MAC_System_Time_Nanoseconds ≤ 0x3B9AC9FF; seconds increment at rollover | | M | |
| TS-07 | SGMII_MAC_TS_BINARY_ROLLOVER | Sub-seconds roll over at 0x7FFFFFFF (0.466 ns per bit) → seconds + 1. | MAC_Timestamp_Control.TSCTRLSSR[9] = 0<br>SSINC for binary mode | Sub-seconds wrap at 0x7FFFFFFF; seconds increment | | M | |

### TX / RX Packet Timestamp

| No | Test Name | Test Description | Bit Enable | Status check | Test on stm32h7 | Priority [L\|M\|H] | Note |
|---|---|---|---|---|---|---|---|
| TS-08 | SGMII_MAC_TX_TIMESTAMP_DESC | Request a TX timestamp per packet. →Timestamp written back in the TX descriptor. | TDES2.TTSE[30] = 1<br>MTL_Operation_Mode.DTXSTS[1] = 0 | TDES3.TTSS[17] = 1<br>TDES0 = ns, TDES1 = s<br>System time read before ≤ TS ≤ after | | H | eth_tx_frame_send_timestamp |
| TS-09 | SGMII_MAC_TX_TIMESTAMP_MISSED | TX timestamps of 2 packets with no read in between (drop TX status). →Second timestamp missed: old one kept, or overwritten. | MTL_Operation_Mode.DTXSTS[1] = 1<br>MAC_Timestamp_Control.TXTSSTSM[24] = 0 / 1 | MAC_Tx_Timestamp_Status_Nanoseconds.TXTSSMIS[31] = 1<br>TS = packet 1 (TXTSSTSM = 0) / packet 2 (TXTSSTSM = 1) | | M | Flow: MAC_ISR_TS_TXTSSIS_flow.md (with #245) |
| TS-10 | SGMII_MAC_RX_TIMESTAMP_DESC | RX timestamp in the context descriptor after the last normal descriptor. | MAC_Timestamp_Control.TSENA[0] = 1, TSENALL[8] = 1 | RDES1.TSA[14] = 1, TD[15] = 0<br>Next descriptor RDES3.CTXT[30] = 1, RDES0 = ns, RDES1 = s | | H | eth_rx_frame_receive_timestamp |
| TS-11 | SGMII_MAC_RX_TIMESTAMP_DROPPED | RX timestamp captured but dropped because the MTL RX FIFO overflowed. | MAC_Timestamp_Control.TSENALL[8] = 1<br>RX FIFO overflow (DMA RX stopped) | RDES1.TD[15] = 1 | | L | |

### Timestamp Snapshot Selection (which packets get a timestamp)

| No | Test Name | Test Description | Bit Enable | Status check | Test on stm32h7 | Priority [L\|M\|H] | Note |
|---|---|---|---|---|---|---|---|
| TS-12 | SGMII_MAC_TS_ALL_PKT | Timestamp every received packet (PTP and non-PTP). | MAC_Timestamp_Control.TSENALL[8] = 1 | RDES1.TSA[14] = 1 for all RX packets | | H | |
| TS-13 | SGMII_MAC_TS_PTP_V2_ETH | Timestamp PTPv2 over Ethernet (EtherType 0x88F7) only. →Non-PTP packets have no timestamp. | TSENALL[8] = 0, TSVER2ENA[10] = 1, TSIPENA[11] = 1 | PTP: RDES1.TSA = 1, PFT[12] = 1, PV[13] = 1, PMT[11:8] = message type<br>Non-PTP: TSA = 0 | | H | |
| TS-14 | SGMII_MAC_TS_PTP_V1_UDP | Timestamp PTPv1 packets only. | TSVER2ENA[10] = 0, TSIPV4ENA[13] = 1 | PTPv1: TSA = 1, PV = 0<br>PTPv2: TSA = 0 | | L | |
| TS-15 | SGMII_MAC_TS_PTP_IPV4_UDP | Timestamp PTP over UDP/IPv4 (port 319). | TSIPV4ENA[13] = 1, TSVER2ENA[10] = 1 | UDP/IPv4 PTP: TSA = 1, RDES1.IPV4[4] = 1 | | M | |
| TS-16 | SGMII_MAC_TS_PTP_IPV6_UDP | Timestamp PTP over UDP/IPv6. | TSIPV6ENA[12] = 1, TSVER2ENA[10] = 1 | UDP/IPv6 PTP: TSA = 1, RDES1.IPV6[5] = 1 | | M | |
| TS-17 | SGMII_MAC_TS_EVENT_MSG_ONLY | Timestamp only the PTP event messages. →General messages (Follow_Up, Delay_Resp, Announce) have no timestamp. | TSEVNTENA[14] = 1, SNAPTYPSEL[17:16] = 01, TSMSTRENA[15] = 0 | Sync, Pdelay_Req, Pdelay_Resp: TSA = 1<br>Follow_Up, Delay_Resp, Announce: TSA = 0 | | M | |
| TS-18 | SGMII_MAC_TS_SNAPTYPSEL_MODE | Snapshot per clock mode (databook Table 8-8). Send all PTP message types per setting. | SNAPTYPSEL[17:16], TSMSTRENA[15], TSEVNTENA[14] | 00/0/1 (subordinate): Sync<br>00/1/1 (manager): Delay_Req<br>01/1/1: Delay_Req, Pdelay_Req, Pdelay_Resp<br>10/x/x: Sync, Delay_Req<br>11/x/x: Pdelay_Req, Pdelay_Resp | | M | |
| TS-19 | SGMII_MAC_TS_MAC_ADDR_FILTER | Timestamp only PTP packets whose DA passes the MAC address filter. | TSENMACADDR[18] = 1<br>MAC_Address1 = PTP DA | Matching DA: TSA = 1<br>Other DA: TSA = 0 | | L | |

### One-Step Timestamp

| No | Test Name | Test Description | Bit Enable | Status check | Test on stm32h7 | Priority [L\|M\|H] | Note |
|---|---|---|---|---|---|---|---|
| TS-20 | SGMII_MAC_TX_ONE_STEP_SYNC | Manager mode: the MAC writes the egress time into originTimestamp of Sync (no Follow_Up needed). | SNAPTYPSEL = 00, TSMSTRENA[15] = 1, TSEVNTENA[14] = 1<br>Context descriptor TDES3.OSTC[27] = 1<br>TDES2.TTSE[30] = 0 | Loopback Sync: originTimestamp ≠ 0, ≈ RX timestamp − path latency<br>correctionField = sub-ns part | | M | Needs the One-Step Timestamp feature: check the company chip |
| TS-21 | SGMII_MAC_TX_ONE_STEP_DELAY_REQ | Subordinate mode: Delay_Req originTimestamp written by the MAC, and the TX timestamp is also returned. | SNAPTYPSEL = 00, TSMSTRENA = 0, TSEVNTENA = 1<br>TDES3.OSTC[27] = 1, TDES2.TTSE[30] = 1 | Delay_Req originTimestamp = TDES0/TDES1 TX timestamp | | M | |
| TS-22 | SGMII_MAC_TX_ONE_STEP_CORRECTION | Transparent clock: correctionField += residence time (egress − ingress reference in the context descriptor). | SNAPTYPSEL = 00, TSEVNTENA = 0<br>TDES3.OSTC[27] = 1, TCMSSV[26] = 1<br>Context TDES0/TDES1 = ingress timestamp | correctionField increased by (egress TS − TDES0/1) | | L | |

### PPS Output

| No | Test Name | Test Description | Bit Enable | Status check | Test on stm32h7 | Priority [L\|M\|H] | Note |
|---|---|---|---|---|---|---|---|
| TS-23 | SGMII_MAC_PPS_FIXED_1PPS | Fixed mode: 1 pulse per second on ptp_pps_o. →Edge at each seconds rollover of the system time. | MAC_PPS_Control.PPSCTRL0[3:0] = 0 | Scope: period 1.000 s, pulse width 1 PTP clock | | M | Flow: MAC_PPS_OUTPUT_flow.md. STM32H7: ETH_PPS_OUT |
| TS-24 | SGMII_MAC_PPS_FIXED_FREQ | Fixed mode: 2ⁿ Hz clock output. | MAC_PPS_Control.PPSCTRL0[3:0] = 1..15<br>TSCTRLSSR[9] = 1 / 0 | Digital: 1 Hz = 537 ms low / 463 ms high; average 2ⁿ⁻¹ Hz<br>Binary: 2ⁿ Hz, 50 % duty | | L | |
| TS-25 | SGMII_MAC_PPS_PTP_SYNC_ALIGN | MAC as PTP subordinate (PTPv2, L2, E2E) to a ptp4l manager; servo through the addend. →Board PPS aligned with the manager's PPS. | TS-05 + TS-13 settings<br>PPSCTRL0 = 0 | Offset < 1 µs after lock<br>Scope: board PPS vs manager PPS, \|Δ\| < 1 µs | | M | Flow: MAC_PPS_OUTPUT_flow.md |
| TS-26 | SGMII_MAC_PPS_FLEX_SINGLE_PULSE | Flexible mode: one pulse at the target time with programmed width. | MAC_PPS_Control.PPSEN0[4] = 1, PPSCMD0 = 0001, TRGTMODSEL0[6:5] = 10/11<br>MAC_PPS0_Width, MAC_PPS0_Target_Time_* | Scope: one pulse at the target time, width = (PPSWIDTH0 + 1) × SSINC | | L | NOT SUPPORT (company chip: fixed PPS only) |
| TS-27 | SGMII_MAC_PPS_FLEX_PULSE_TRAIN | Flexible mode: start a pulse train, stop at a time, stop now, cancel start, cancel stop. | PPSEN0[4] = 1, PPSCMD0 = 0010 / 0100 / 0101 / 0011 / 0110<br>MAC_PPS0_Interval, MAC_PPS0_Width | Scope: period = (PPSINT0 + 1) × SSINC; train starts and stops per command<br>PPSCMD0 self-clears; TRGTBUSY0 = 0 | | L | NOT SUPPORT (company chip: fixed PPS only) |
| TS-28 | SGMII_MAC_PPS_FLEX_TRGTMODSEL | Target time also starts the PPS (10) or only starts the PPS (11). | TRGTMODSEL0[6:5] = 10 / 11 | 10: PPS starts + TSTARGT0 = 1<br>11: PPS starts, TSTARGT0 = 0 | | L | NOT SUPPORT (company chip: fixed PPS only) |

Two things need confirming on the company chip before these rows are final:
- **One-step timestamping (TS-20 to TS-22) is an optional feature.** Check that it was enabled in your chip's EQOS configuration.
- **TS-02's pass limit depends on the PTP clock.** Its accuracy depends on what drives `clk_ptp_ref_i`.

Should I also write these rows into `MK Ethernet test plan.md`?