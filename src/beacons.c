#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <nrf_802154.h>
#include <zboss_api.h>
#include <zb_macll.h>
#include <zb_transceiver.h>
#include "beacons.h"
#include "power_mode.h"

zb_uint8_t water_platform_get_next_packet(zb_bufid_t buf);

/* Only the Zigbee thread accesses these. Retain no network identifiers. */
struct beacon {
	int64_t time;
	uint8_t channel, lqi;
	int8_t rssi;
	bool permit, capacity;
};

static struct beacon recent[8];
static unsigned int received;

static void observe_beacon(const uint8_t *frame, size_t len, uint8_t channel,
			   uint8_t lqi, int8_t rssi)
{
	/* Legacy short-source beacons only. Require a sequence number, no
	 * destination or security header, no GTS descriptors or pending addresses.
	 * The Nordic PSDU includes the two FCS bytes. Ignore unfamiliar layouts.
	 */
	if (len < 28 || (sys_get_le16(frame) & 0xefff) != 0x8000 ||
	    (frame[9] & 7) || (frame[10] & 0x77) || frame[11] || (frame[12] & 15) != 2) {
		return;
	}
	recent[received++ % ARRAY_SIZE(recent)] = (struct beacon){
		.time = k_uptime_get(), .channel = channel, .lqi = lqi, .rssi = rssi,
		.permit = (frame[8] & BIT(7)) != 0, .capacity = (frame[13] & BIT(7)) != 0,
	};
}

zb_uint8_t zb_trans_get_next_packet(zb_bufid_t buf)
{
	zb_uint8_t ok = water_platform_get_next_packet(buf);
	if (ok && power_booted_on_usb()) {
		const zb_macll_metadata_t *meta = ZB_MACLL_GET_METADATA(buf);
		observe_beacon(zb_buf_begin(buf), zb_buf_len(buf), nrf_802154_channel_get(),
			       meta->lqi, meta->power);
	}
	return ok;
}

void print_beacons(void)
{
	printk("Legacy beacons at meter: %u since USB boot, parent LQI minimum 32\n", received);
	for (unsigned int i = 0; i < MIN(received, ARRAY_SIZE(recent)); ++i) {
		const struct beacon *b = &recent[(received - i - 1) % ARRAY_SIZE(recent)];
		printk("Beacon %u: age %lld ms, radio channel %u, LQI %u, RSSI %d dBm, permit %d, ED capacity %d\n",
		       received - i, k_uptime_get() - b->time, b->channel, b->lqi, b->rssi,
		       b->permit, b->capacity);
	}
}
