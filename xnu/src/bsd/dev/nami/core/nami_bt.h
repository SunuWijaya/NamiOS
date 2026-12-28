/*
 * NamiOS Bluetooth HCI H4 driver-to-core transport contract (SYS-22).
 *
 * core/sweet_btbridge.c implements the vendor-neutral byte pipe between iOS
 * userland (bluetoothd / BlueTool via /dev/cu.bluetooth, /dev/uart.bluetooth,
 * com.apple.uart.bluetooth, and Skywalk com.apple.uart.sk.bluetooth) and any
 * underlying Bluetooth controller driver.
 *
 * Nothing in core/ interprets vendor-specific HCI commands, IBS sleep bytes,
 * firmware TLV patches, or UART/USB/SPI registers: the bridge only moves raw
 * H4 byte streams between two 16 KiB rings (h2b and b2h).
 *
 * Any Bluetooth controller driver (Qualcomm WCN399x UART/IBS, Broadcom UART/
 * PCIe, HCI-over-USB, HCI-over-SPI, or a userland bridge on /dev/btbridge)
 * plugs in by:
 *   1. Checking sweet_btbridge_kernel_on() (false when userland /dev/btbridge
 *      owns the controller via sweetbtk=0).
 *   2. Registering its controller metadata via nami_bt_register_driver().
 *   3. Draining host-to-controller H4 bytes with sweet_btbridge_from_host()
 *      and delivering controller-to-host H4 bytes with sweet_btbridge_to_host().
 *   4. Calling nami_bt_unregister_driver() if the controller detaches.
 */
#ifndef _NAMI_BT_H_
#define _NAMI_BT_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum nami_bt_transport {
	NAMI_BT_TRANSPORT_NONE     = 0,
	NAMI_BT_TRANSPORT_USERLAND = 1,  /* userland daemon on /dev/btbridge */
	NAMI_BT_TRANSPORT_UART     = 2,  /* H4 / H4+IBS over serial UART */
	NAMI_BT_TRANSPORT_USB      = 3,  /* HCI over USB */
	NAMI_BT_TRANSPORT_SPI      = 4,  /* HCI over SPI */
	NAMI_BT_TRANSPORT_SDIO     = 5,  /* HCI over SDIO */
	NAMI_BT_TRANSPORT_PCIE     = 6,  /* HCI over PCIe (e.g. Broadcom/Exynos/Tensor) */
	NAMI_BT_TRANSPORT_SHM      = 7,  /* HCI over shared memory / IPC (e.g. MediaTek/AoC) */
};

#define NAMI_BT_NAME_MAX           64

#define NAMI_BT_DRIVER_INFO_ABI_VERSION 1u

struct nami_bt_driver_info {
	NAMI_ABI_HEADER;
	const char *driver_name;         /* e.g. "qcom-wcn399x", "hci-usb" */
	uint32_t    transport;           /* enum nami_bt_transport */
	uint32_t    max_frame;           /* max H4 frame size in bytes (0 = unspecified) */
};

int  nami_bt_register_driver(const struct nami_bt_driver_info *info);
void nami_bt_unregister_driver(void);

bool sweet_btbridge_kernel_on(void);
int  sweet_btbridge_from_host(uint8_t *buf, unsigned cap, unsigned *n);
void sweet_btbridge_to_host(const uint8_t *buf, unsigned len);

static inline bool
nami_bt_kernel_mode(void)
{
	return sweet_btbridge_kernel_on();
}

static inline int
nami_bt_from_host(uint8_t *buf, unsigned cap, unsigned *n)
{
	return sweet_btbridge_from_host(buf, cap, n);
}

static inline void
nami_bt_to_host(const uint8_t *buf, unsigned len)
{
	sweet_btbridge_to_host(buf, len);
}

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_BT_H_ */
