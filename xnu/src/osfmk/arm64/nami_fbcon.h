/*
 * nami_fbcon.h — NamiOS early framebuffer serial console extracted out of
 * pexpert/arm/pe_serial.c (SYS-42).
 */
#ifndef _ARM64_NAMI_FBCON_H_
#define _ARM64_NAMI_FBCON_H_

#include <stdbool.h>
#include <stdint.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

bool nami_fbcon_probe(void);
void nami_fbcon_init(void);
unsigned int nami_fbcon_transmit_ready(void);
void nami_fbcon_transmit_data(uint8_t c);
unsigned int nami_fbcon_receive_ready(void);
uint8_t nami_fbcon_receive_data(void);

#endif /* ARM64_BOARD_CONFIG_NAMI */

#endif /* _ARM64_NAMI_FBCON_H_ */
