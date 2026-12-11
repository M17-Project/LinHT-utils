/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include "../../rxagc/rx_level.h" /* the level for the AGC of the chip holder */
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <arpa/inet.h>
#include <zmq.h>
#include <alsa/asoundlib.h>

#define ZMQ_LEN 2048
#define BYTES_PER_PERIOD (ZMQ_LEN * sizeof(int32_t)) // for ALSA
#define BSB_RX_DEV "hw:SX1255"
#define BSB_TX_DEV "hw:SX1255,1"
#define RX_IPC  "/tmp/bsb_rx"
#define TX_IPC  "/tmp/bsb_tx"
#define PTT_IPC "ipc:///tmp/ptt_msg"

uint32_t rate = 500000;
int32_t rx_buff[ZMQ_LEN], tx_buff[ZMQ_LEN*16];
uint8_t pmt_buff[64];
int retval;
snd_pcm_t *bsb_rx;
snd_pcm_t *bsb_tx;
snd_pcm_hw_params_t *dev_params;
void *zmq_ctx;
void *zmq_pub;
void *zmq_sub;
void *zmq_ptt_sub;

uint8_t sot_pmt[10], eot_pmt[10];

//struct timeval tv_start, tv_now;
//int64_t t_sust = 4*40e3;	//default sustain time in microseconds (4 M17 frames)

typedef enum
{
	STATE_RX,
	STATE_TX
} state_t;

state_t radio_state = STATE_RX;

// set by SIGINT/SIGTERM, the main loop exits and cleans up
static volatile sig_atomic_t stop_requested = 0;

// set on an ALSA error that recovery can not fix, the program exits with an
// error and systemd restarts it (Restart=on-failure)
static int fatal_error = 0;

static void stop_handler(int sig)
{
	(void)sig;
	stop_requested = 1;
}

// report ALSA setup errors, return the error code unchanged
static int alsa_check(int err, const char *what)
{
	if (err < 0)
		fprintf(stderr, "ALSA: %s failed: %s\n", what, snd_strerror(err));
	return err;
}

static void cleanup(void)
{
	fprintf(stderr, "Cleaning up...\n");
	snd_pcm_drop(bsb_rx);
	snd_pcm_close(bsb_rx);
	snd_pcm_drop(bsb_tx);
	snd_pcm_close(bsb_tx);

	// do not wait for undelivered messages when closing
	int linger = 0;
	zmq_setsockopt(zmq_pub, ZMQ_LINGER, &linger, sizeof(linger));
	zmq_setsockopt(zmq_sub, ZMQ_LINGER, &linger, sizeof(linger));
	zmq_setsockopt(zmq_ptt_sub, ZMQ_LINGER, &linger, sizeof(linger));
	zmq_close(zmq_pub);
	zmq_close(zmq_sub);
	zmq_close(zmq_ptt_sub);
	zmq_ctx_term(zmq_ctx);
}

uint8_t string_to_pmt(uint8_t *pmt, const char *msg)
{
	uint16_t len = htons(strlen(msg));
	pmt[0] = 2;					// pmt type - zmq message
	memcpy(&pmt[1], &len, 2);	// length, big endian (pmt+1 is not aligned)
	memcpy(&pmt[3], msg, strlen(msg));

	return 3 + strlen(msg);
}

int64_t time_diff_us(struct timeval a, struct timeval b)
{
    return (a.tv_sec - b.tv_sec)*1000000L + (a.tv_usec - b.tv_usec);
}

// Write one block (ZMQ_LEN/2 frames) to the TX device.
// Returns 0 when it was written, 1 when the device did not accept data within
// 100 ms (e.g. no I2S clock from the SX1255) or a signal arrived, -1 on an
// error that recovery can not fix. Without the timeout, a missing clock would
// block snd_pcm_writei() forever and EOT would never be handled.
static int tx_write_block(const int32_t *p)
{
	snd_pcm_uframes_t left = ZMQ_LEN / 2;

	while (left > 0 && !stop_requested)
	{
		int w = snd_pcm_wait(bsb_tx, 100);
		if (w == 0)
			return 1;
		if (w < 0)
		{
			if (snd_pcm_recover(bsb_tx, w, 1) < 0)
				return -1;
			continue;
		}

		snd_pcm_sframes_t written = snd_pcm_writei(bsb_tx, p, left);
		if (written < 0)
		{
			if (written == -EAGAIN)
				continue;
			if (snd_pcm_recover(bsb_tx, (int)written, 1) < 0)
				return -1;
			continue;
		}

		// a short write (e.g. interrupted by a signal) continues where it stopped
		p    += (size_t)written * 2; // 2 samples (I, Q) per frame
		left -= (snd_pcm_uframes_t)written;
	}

	return (left == 0) ? 0 : 1;
}

void tx_stop_cleanup(void)
{
	// stop/reset PCM devices
	snd_pcm_drop(bsb_tx);      	// stop TX immediately
	snd_pcm_prepare(bsb_tx);   	// reset TX device for next use
	snd_pcm_drop(bsb_rx);      	// stop device
	snd_pcm_prepare(bsb_rx);   	// reset device

	snd_pcm_start(bsb_rx);
	
	// switch state
	radio_state = STATE_RX;
}
void rx_stop_cleanup(void)
{
	// stop/reset PCM devices
	snd_pcm_drop(bsb_rx);		// stop RX immediately
	snd_pcm_prepare(bsb_rx);    // reset RX device for next use
	snd_pcm_drop(bsb_tx);       // stop device
	snd_pcm_prepare(bsb_tx);    // reset device
	
	// switch state
	radio_state = STATE_TX;
	
	// make sure the TX starts with new baseband data (discard queued baseband)
	while (zmq_recv(zmq_sub, tx_buff, sizeof(tx_buff), ZMQ_DONTWAIT) > 0);
}

int main(void)
{
	// no SA_RESTART, so blocking ALSA and ZMQ calls return early on a signal
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stop_handler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL); // systemd stops the service with SIGTERM
	
	zmq_ctx = zmq_ctx_new();
	zmq_pub = zmq_ctx ? zmq_socket(zmq_ctx, ZMQ_PUB) : NULL;
	zmq_sub = zmq_ctx ? zmq_socket(zmq_ctx, ZMQ_SUB) : NULL;
	zmq_ptt_sub = zmq_ctx ? zmq_socket(zmq_ctx, ZMQ_SUB) : NULL;
	if (!zmq_pub || !zmq_sub || !zmq_ptt_sub)
	{
		fprintf(stderr, "ZeroMQ: can not create the sockets.\nExiting.\n");
		return -1;
	}
	zmq_setsockopt(zmq_sub, ZMQ_SUBSCRIBE, "", 0); // no filters
	zmq_setsockopt(zmq_ptt_sub, ZMQ_SUBSCRIBE, "", 0); // no filters
	
	if (zmq_bind(zmq_pub, "ipc://" RX_IPC) != 0) // "tcp://*:17001"
    {
        printf("ZeroMQ: baseband PUB binding error.\nExiting.\n");
        return -1;
    }
	
	if (zmq_bind(zmq_sub, "ipc://" TX_IPC) != 0) // "tcp://*:17002"
    {
        printf("ZeroMQ: baseband SUB binding error.\nExiting.\n");
        return -1;
    }
	
	if (zmq_connect(zmq_ptt_sub, PTT_IPC) != 0)
    {
        printf("ZeroMQ: PTT SUB connection error.\nExiting.\n");
        return -1;
    }	
	
	retval = snd_pcm_open(&bsb_rx, BSB_RX_DEV, SND_PCM_STREAM_CAPTURE, 0);
	if (retval != 0)
	{
		fprintf(stderr, "Failed to open baseband input device\n");
		return -1;
	}

	retval = snd_pcm_open(&bsb_tx, BSB_TX_DEV, SND_PCM_STREAM_PLAYBACK, 0);
	if (retval != 0)
	{
		fprintf(stderr, "Failed to open baseband output device\n");
		return -1;
	}
	
	// RX
	snd_pcm_hw_params_malloc(&dev_params);
	// The SX1255 is the I2S clock master, so the rate here is nominal.
	// Failures of the individual settings are reported but not fatal.
	alsa_check(snd_pcm_hw_params_any(bsb_rx, dev_params), "RX hw_params_any");
	alsa_check(snd_pcm_hw_params_set_access(bsb_rx, dev_params, SND_PCM_ACCESS_RW_INTERLEAVED), "RX set_access");
	alsa_check(snd_pcm_hw_params_set_format(bsb_rx, dev_params, SND_PCM_FORMAT_S32_LE), "RX set_format");
	alsa_check(snd_pcm_hw_params_set_channels(bsb_rx, dev_params, 2), "RX set_channels");
	alsa_check(snd_pcm_hw_params_set_rate(bsb_rx, dev_params, rate, 0), "RX set_rate");
	alsa_check(snd_pcm_hw_params_set_period_size(bsb_rx, dev_params, ZMQ_LEN, 0), "RX set_period_size");
	retval = alsa_check(snd_pcm_hw_params(bsb_rx, dev_params), "RX hw_params");
	snd_pcm_hw_params_free(dev_params);
	if (retval < 0)
		return -1;
	
	// TX
	snd_pcm_hw_params_malloc(&dev_params);
	// The SX1255 is the I2S clock master, so the rate here is nominal.
	// Failures of the individual settings are reported but not fatal.
	alsa_check(snd_pcm_hw_params_any(bsb_tx, dev_params), "TX hw_params_any");
	alsa_check(snd_pcm_hw_params_set_access(bsb_tx, dev_params, SND_PCM_ACCESS_RW_INTERLEAVED), "TX set_access");
	alsa_check(snd_pcm_hw_params_set_format(bsb_tx, dev_params, SND_PCM_FORMAT_S32_LE), "TX set_format");
	alsa_check(snd_pcm_hw_params_set_channels(bsb_tx, dev_params, 2), "TX set_channels");
	alsa_check(snd_pcm_hw_params_set_rate(bsb_tx, dev_params, rate, 0), "TX set_rate");
	alsa_check(snd_pcm_hw_params_set_period_size(bsb_tx, dev_params, ZMQ_LEN, 0), "TX set_period_size");
	retval = alsa_check(snd_pcm_hw_params(bsb_tx, dev_params), "TX hw_params");
	snd_pcm_hw_params_free(dev_params);
	if (retval < 0)
		return -1;
	
	if (alsa_check(snd_pcm_prepare(bsb_rx), "RX prepare") < 0)
		return -1;

	if (alsa_check(snd_pcm_prepare(bsb_tx), "TX prepare") < 0)
		return -1;
	
	string_to_pmt(sot_pmt, "SOT");
	string_to_pmt(eot_pmt, "EOT");
		
	fprintf(stderr, "Running...\n");

	zmq_pollitem_t zitems[] =
	{
		{ zmq_ptt_sub, 0, ZMQ_POLLIN, 0 },
		{ zmq_sub,     0, ZMQ_POLLIN, 0 },
	};

	while (!stop_requested)
	{
		// handle PTT + TX baseband readiness (non-blocking)
		zmq_poll(zitems, 2, 0);   // no wait, just update revents

		if (zitems[0].revents & ZMQ_POLLIN)
		{
			int r = zmq_recv(zmq_ptt_sub, (uint8_t*)pmt_buff, sizeof(pmt_buff), ZMQ_DONTWAIT);

			if (r < 0)
			{
				; // nothing received (e.g. interrupted by a signal)
			}
			else if (r == 6 && memcmp(pmt_buff, sot_pmt, 6) == 0)
			{
				fprintf(stderr, "PTT pressed\n");
				rx_stop_cleanup();
			}
			else if (r == 6 && memcmp(pmt_buff, eot_pmt, 6) == 0)
			{
				fprintf(stderr, "PTT released\n");
				tx_stop_cleanup();
				//gettimeofday(&tv_start, NULL);
			}
			/*else if (strncmp((char*)&pmt_buff[3], "SUST", 4) == 0)
			{
				int32_t val = atoi((char*)&pmt_buff[7]);
				t_sust = (int64_t)val * 1000;
				fprintf(stderr, "Setting sustain time to %d ms\n", val);
			}*/
			else
			{
				fprintf(stderr, "Unrecognized PMT message\n");
			}
		}

		// RX state
		if (radio_state == STATE_RX)
		{
			// snd_pcm_wait() does not start a prepared capture stream (after
			// start-up, or after snd_pcm_recover()), so start it here
			if (snd_pcm_state(bsb_rx) == SND_PCM_STATE_PREPARED)
				snd_pcm_start(bsb_rx);

			// wait for RX device to be ready, up to 100 ms
			int w = snd_pcm_wait(bsb_rx, 100);
			if (w < 0)
			{
				if (snd_pcm_recover(bsb_rx, w, 1) < 0)
				{
					fprintf(stderr, "RX: unrecoverable error: %s\n", snd_strerror(w));
					fatal_error = 1;
					break;
				}
				continue;
			}
			else if (w == 0)
			{
				// no data yet (e.g. no I2S clock from the SX1255), do not
				// block in readi, go back and check for PTT messages
				continue;
			}

			snd_pcm_sframes_t n = snd_pcm_readi(bsb_rx, rx_buff, ZMQ_LEN/2);

			if (n < 0)
			{
				// overrun (-EPIPE), suspend or signal: recover and read again
				if (snd_pcm_recover(bsb_rx, (int)n, 1) < 0)
				{
					fprintf(stderr, "RX: unrecoverable error: %s\n", snd_strerror((int)n));
					fatal_error = 1;
					break;
				}
				continue;
			}
			else if ((uint32_t)n < ZMQ_LEN/2)
			{
				// short read - ignore
				continue;
			}

			rx_level_feed("zmq_proxy", rx_buff, ZMQ_LEN / 2);
			zmq_send(zmq_pub, (uint8_t*)rx_buff,
					 ZMQ_LEN * sizeof(*rx_buff),
					 ZMQ_DONTWAIT);
		}

		// TX state
		else if (radio_state == STATE_TX)
		{
			zmq_poll(zitems, 2, 10);   // Repoll but this time blocking to prevent busy loop

			// new baseband from UDP/ZMQ side?
			if (zitems[1].revents & ZMQ_POLLIN)
			{
				int r = zmq_recv(zmq_sub, (uint8_t*)tx_buff, sizeof(tx_buff), 0); // blocking is fine here

				// zmq_recv() returns the full message size, but stores at most
				// sizeof(tx_buff) bytes: never read past what was stored
				if (r > (int)sizeof(tx_buff))
				{
					fprintf(stderr, "TX: %d-byte message truncated to %d bytes\n", r, (int)sizeof(tx_buff));
					r = (int)sizeof(tx_buff);
				}

				if (r > 0)
				{
					int bytes_left = r;
					const int32_t *p = tx_buff;

					// write all full periods contained in this ZMQ message
					while (bytes_left >= (int)BYTES_PER_PERIOD && radio_state == STATE_TX && !stop_requested)
					{
						int ret = tx_write_block(p);

						if (ret < 0)
						{
							fprintf(stderr, "TX: unrecoverable error, exiting\n");
							fatal_error = 1;
							break;
						}
						if (ret > 0)
						{
							// no clock or a signal: drop the rest of this message
							// and go back to the main loop, so EOT is still handled
							if (!stop_requested)
								fprintf(stderr, "TX: device not ready, dropping %d bytes\n", bytes_left);
							break;
						}

						p          += ZMQ_LEN;
						bytes_left -= BYTES_PER_PERIOD;
					}

					// any leftover bytes (less than one full period) are ignored,
					// the sender has to send whole periods
				}
			}

			// check if the "tx sustain" time has elapsed
			/*if (tv_start.tv_sec != 0)
			{
				gettimeofday(&tv_now, NULL);
				if (time_diff_us(tv_now, tv_start) >= t_sust)
				{
					tx_stop_cleanup();
					fprintf(stderr, " TX sustain time elapsed\n");
					tv_start.tv_sec = 0;
				}
			}*/
		}

		if (fatal_error)
			break;
	}
	
	cleanup();
	return fatal_error ? 1 : 0;
}
