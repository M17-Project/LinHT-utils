/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-tx-off: turn the LinHT transmitter off, whoever left it on.
 *
 * The board PA, the TX stage and PA driver of the SX1255, the RF switch to
 * RX and the red LED. Run by systemd when gui_test has ended (ExecStopPost),
 * also after a crash or SIGKILL, where gui_test cannot clean up itself.
 * Every step is tried even if another one fails.
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/spi/spidev.h>
#include <liblinht-ctrl.h>

#define SPI_DEV "/dev/spidev0.0"
#define SX1255_REG_MODE 0x00
#define SX1255_MODE_TX 0x0C /* PA driver (bit 3) and TX (bit 2) */

static int xfer(int fd, uint8_t addr, uint8_t val, uint8_t *in)
{
	uint8_t tx[2] = {addr, val}, rx[2] = {0, 0};
	struct spi_ioc_transfer t;

	memset(&t, 0, sizeof(t));
	t.tx_buf = (unsigned long)tx;
	t.rx_buf = (unsigned long)rx;
	t.len = 2;
	t.speed_hz = 500000;
	t.bits_per_word = 8;
	if (ioctl(fd, SPI_IOC_MESSAGE(1), &t) < 0)
		return -1;
	if (in)
		*in = rx[1];
	return 0;
}

/* plain SPI, the reset line of the SX1255 is not needed (nor touched) */
static int sx1255_tx_off(void)
{
	uint8_t mode, chk;
	int ret = -1, fd = open(SPI_DEV, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		return -1;
	if (xfer(fd, SX1255_REG_MODE, 0, &mode) == 0 &&
	    xfer(fd, 0x80 | SX1255_REG_MODE, mode & (uint8_t)~SX1255_MODE_TX, NULL) == 0 &&
	    xfer(fd, SX1255_REG_MODE, 0, &chk) == 0 && (chk & SX1255_MODE_TX) == 0)
		ret = 0;
	close(fd);
	return ret;
}

int main(void)
{
	int err = 0;

	if (linht_ctrl_pa_enable_set(false) != 0) {
		fprintf(stderr, "linht-tx-off: board PA: failed\n");
		err = 1;
	}
	if (sx1255_tx_off() != 0) {
		fprintf(stderr, "linht-tx-off: SX1255 TX: failed\n");
		err = 1;
	}
	if (linht_ctrl_tx_rx_switch_set(false) != 0) {
		fprintf(stderr, "linht-tx-off: RF switch: failed\n");
		err = 1;
	}
	linht_ctrl_red_led_set(false);
	return err;
}
