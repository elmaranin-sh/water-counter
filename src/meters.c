#include <errno.h>
#include <string.h>
#include <hal/nrf_gpio.h>
#include <soc.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kvss/nvs.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include "meter.h"
#include "power_mode.h"

#define WATER_METERS DEVICE_DT_GET(DT_NODELABEL(water_meters))
#define DEFAULT_LITRES_PER_CYCLE 10
#define DEFAULT_CLOSED_PERCENT 40
#define DEFAULT_TIMEOUT_SECONDS 120
#define MAX_TIMEOUT_SECONDS 600U
#define RECORD_ID 1
#define NETWORK_RESET_ID 2
#define NETWORK_RESET_TOKEN 0x5a425253U

static struct nvs_fs journal = {
	.flash_device = PARTITION_DEVICE(meter_journal),
	.offset = PARTITION_OFFSET(meter_journal),
	.sector_size = 4096,
	.sector_count = PARTITION_SIZE(meter_journal) / 4096,
};
static K_MUTEX_DEFINE(lock);
static struct meter_state state;
static int storage_status = -ENODEV;
static int64_t deadline;
static bool dirty;

static void service(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(service_work, service);

static uint32_t checksum(const struct meter_state *record)
{
	return crc32_ieee((const uint8_t *)record, offsetof(struct meter_state, checksum));
}

static int save(void)
{
	state.checksum = checksum(&state);
	ssize_t result = nvs_write(&journal, RECORD_ID, &state, sizeof(state));

	dirty = result < 0;
	if (dirty) {
		printk("Meter journal write failed (%d)\n", (int)result);
		k_work_reschedule(&service_work, K_SECONDS(1));
		return result;
	}
	radio_changed();
	display_request();
	return 0;
}

static void close_session(void)
{
	if (state.active[COLD] || state.active[HOT]) {
		memcpy(state.last, state.active, sizeof(state.last));
	}
	memcpy(state.last_cl, state.active_cl, sizeof(state.last_cl));
	memset(state.active_cl, 0, sizeof(state.active_cl));
	state.has_last_session = true;
	state.session_active = false;
	memset(state.active, 0, sizeof(state.active));
	deadline = 0;
}

static void service(struct k_work *work)
{
	k_mutex_lock(&lock, K_FOREVER);
	int64_t remaining = deadline - k_uptime_get();
	if (deadline && remaining <= 0) {
		close_session();
		dirty = true;
	}
	if (dirty) {
		save();
	}
	if (deadline && !dirty) {
		k_work_reschedule(&service_work, K_MSEC(MAX(1, remaining)));
	}
	k_mutex_unlock(&lock);
}

/* Version 1 stored edge counts and used a fixed rate of 10 litres per edge. */
struct meter_state_v1 {
	uint32_t version;
	struct {
		uint32_t pulses, anchor_pulses, anchor_litres, calibration_id;
	} dial[METER_COUNT];
	uint32_t active[METER_COUNT], last[METER_COUNT], checksum;
};

struct meter_state_v2 {
	uint32_t version;
	struct dial dial[METER_COUNT];
	uint32_t active[METER_COUNT], last[METER_COUNT];
	uint16_t litres_per_edge, session_timeout_minutes;
	uint32_t checksum;
};

struct meter_state_v3 {
	uint32_t version;
	struct dial dial[METER_COUNT];
	uint32_t active[METER_COUNT], last[METER_COUNT];
	uint64_t active_cl[METER_COUNT], last_cl[METER_COUNT];
	struct meter_cycle cycle[METER_COUNT];
	uint16_t closed_percent[METER_COUNT];
	bool session_active, has_last_session;
	uint16_t litres_per_cycle, session_timeout_minutes;
	uint32_t checksum;
};

/* Versions 3 and 4 share all meter fields before the timeout. */
BUILD_ASSERT(offsetof(struct meter_state_v3, litres_per_cycle) ==
	     offsetof(struct meter_state, litres_per_cycle));

static const struct gpio_dt_spec contacts[METER_COUNT] = {
	[COLD] = GPIO_DT_SPEC_GET(DT_NODELABEL(cold_meter), gpios),
	[HOT] = GPIO_DT_SPEC_GET(DT_NODELABEL(hot_meter), gpios),
};

static int meter_init(void)
{
	if (power_booted_on_usb()) {
		/* Keep disconnected bench inputs open. Preserve gpio-keys' edge triggers. */
		const nrf_gpio_pin_pull_t pull = NRF_GPIO_PIN_PULLUP;
		nrf_gpio_reconfigure(NRF_DT_GPIOS_TO_PSEL(DT_NODELABEL(hot_meter), gpios),
				     NULL, NULL, &pull, NULL, NULL);
		nrf_gpio_reconfigure(NRF_DT_GPIOS_TO_PSEL(DT_NODELABEL(cold_meter), gpios),
				     NULL, NULL, &pull, NULL, NULL);
	}
	int err = nvs_mount(&journal);
	if (err) {
		return err;
	}
	union {
		struct meter_state current;
		struct meter_state_v1 old;
		struct meter_state_v2 v2;
		struct meter_state_v3 v3;
	} record;
	ssize_t len = nvs_read(&journal, RECORD_ID, &record, sizeof(record));
	state.version = 4;
	state.closed_percent[COLD] = DEFAULT_CLOSED_PERCENT;
	state.closed_percent[HOT] = DEFAULT_CLOSED_PERCENT;
	state.litres_per_cycle = DEFAULT_LITRES_PER_CYCLE;
	state.session_timeout_seconds = DEFAULT_TIMEOUT_SECONDS;
	bool needs_save = false;
	if (len == sizeof(record.old) && record.old.version == 1) {
		const struct meter_state_v1 *old = &record.old;
		if (old->checksum != crc32_ieee((const uint8_t *)old, offsetof(struct meter_state_v1, checksum))) {
			return -EIO;
		}
		for (int i = 0; i < METER_COUNT; i++) {
			struct dial *dial = &state.dial[i];
			dial->anchor_litres = old->dial[i].anchor_litres;
			dial->calibration_id = old->dial[i].calibration_id;
			if (dial->calibration_id) {
				dial->consumed_litres = 10ULL * (old->dial[i].pulses - old->dial[i].anchor_pulses);
			}
		}
		memcpy(state.active, old->active, sizeof(state.active));
		memcpy(state.last, old->last, sizeof(state.last));
		needs_save = true;
	} else if (len == sizeof(record.v2) && record.v2.version == 2 &&
		   record.v2.checksum == crc32_ieee((const uint8_t *)&record.v2, offsetof(struct meter_state_v2, checksum))) {
		memcpy(state.dial, record.v2.dial, sizeof(state.dial));
		state.dial[COLD].pulses = state.dial[HOT].pulses = 0;
		memcpy(state.active, record.v2.active, sizeof(state.active));
		memcpy(state.last, record.v2.last, sizeof(state.last));
		if (record.v2.session_timeout_minutes) {
			state.session_timeout_seconds = 60U * record.v2.session_timeout_minutes;
		}
		needs_save = true;
	} else if (len == sizeof(record.v3) && record.v3.version == 3 &&
		   record.v3.checksum == crc32_ieee((const uint8_t *)&record.v3, offsetof(struct meter_state_v3, checksum)) &&
		   record.v3.litres_per_cycle && record.v3.session_timeout_minutes) {
		memcpy(&state, &record.v3, offsetof(struct meter_state_v3, session_timeout_minutes));
		state.version = 4;
		state.session_timeout_seconds = 60U * record.v3.session_timeout_minutes;
		needs_save = true;
	} else if (len == sizeof(state) && record.current.version == 4 &&
		   record.current.checksum == checksum(&record.current) &&
		   record.current.litres_per_cycle && record.current.session_timeout_seconds) {
		memcpy(&state, &record.current, sizeof(state));
	} else if (len != -ENOENT) {
		return -EIO;
	}
	if (needs_save && record.current.version < 3) {
		for (int i = 0; i < METER_COUNT; i++) {
			state.active_cl[i] = 100ULL * state.active[i];
			state.last_cl[i] = 100ULL * state.last[i];
		}
		state.session_active = state.active[COLD] || state.active[HOT];
		state.has_last_session = state.last[COLD] || state.last[HOT];
	}
	if (state.session_timeout_seconds > MAX_TIMEOUT_SECONDS) {
		state.session_timeout_seconds = MAX_TIMEOUT_SECONDS;
		needs_save = true;
	}
	for (int i = 0; i < METER_COUNT; i++) {
		struct meter_cycle *cycle = &state.cycle[i];
		int closed = gpio_pin_get_dt(&contacts[i]);
		/* A matching contact can resume the saved cycle after a restart. */
		if (closed != 0 || !cycle->litres) {
			struct meter_cycle baseline = {.anchored = closed == 1};
			needs_save |= cycle->anchored != baseline.anchored || cycle->litres != 0;
			*cycle = baseline;
		}
	}
	storage_status = 0;
	if (state.session_active) {
		close_session();
		needs_save = true;
	}
	if (needs_save) {
		save();
	}
	return 0;
}

SYS_INIT(meter_init, APPLICATION, 95);

/* A separate journal key survives a power cycle without changing the meter record. */
int journal_request_network_reset(void)
{
	const uint32_t token = NETWORK_RESET_TOKEN;
	k_mutex_lock(&lock, K_FOREVER);
	ssize_t result = storage_status ? storage_status :
		nvs_write(&journal, NETWORK_RESET_ID, &token, sizeof(token));
	k_mutex_unlock(&lock);
	return result < 0 ? result : 0;
}

int journal_take_network_reset(void)
{
	uint32_t token;
	k_mutex_lock(&lock, K_FOREVER);
	ssize_t len = storage_status ? storage_status :
		nvs_read(&journal, NETWORK_RESET_ID, &token, sizeof(token));
	int result = 0;
	if (len == sizeof(token) && token == NETWORK_RESET_TOKEN) {
		/* Consume before starting ZBOSS so the next boot retains the new pairing. */
		int err = nvs_delete(&journal, NETWORK_RESET_ID);
		result = err ? err : 1;
	} else if (len != -ENOENT) {
		result = len < 0 ? len : -EIO;
	}
	k_mutex_unlock(&lock);
	return result;
}

void meter_format_session_litres(char *text, size_t size, uint64_t cl)
{
	unsigned int fraction = cl % 100;
	unsigned long long whole = cl / 100;
	if (fraction % 10) {
		snprintk(text, size, "%llu.%02u", whole, fraction);
	} else if (fraction) {
		snprintk(text, size, "%llu.%u", whole, fraction / 10);
	} else {
		snprintk(text, size, "%llu", whole);
	}
}

uint64_t meter_litres(const struct dial *dial)
{
	return dial->anchor_litres + dial->consumed_litres;
}

int meter_snapshot(struct meter_state *out)
{
	k_mutex_lock(&lock, K_FOREVER);
	int err = dirty ? -EIO : storage_status;
	if (!err) {
		*out = state;
	}
	k_mutex_unlock(&lock);
	return err;
}

int meter_calibrate(enum meter_channel channel, uint32_t litres, uint32_t request_id)
{
	k_mutex_lock(&lock, K_FOREVER);
	int err = storage_status;
	struct dial *dial = &state.dial[channel];
	if (!err && request_id && dial->calibration_id == request_id) {
		err = dial->anchor_litres == litres ? 0 : -EINVAL;
	} else if (!err && (!request_id || request_id != dial->calibration_id + 1U)) {
		err = -EINVAL;
	} else if (!err) {
		struct dial previous = *dial;
		dial->anchor_litres = litres;
		dial->pulses = 0;
		dial->consumed_litres = 0;
		dial->calibration_id = request_id;
		bool previous_skip = state.cycle[channel].skip_calibrated_total;
		state.cycle[channel].skip_calibrated_total = state.cycle[channel].litres != 0;
		err = save();
		if (err) {
			*dial = previous;
			state.cycle[channel].skip_calibrated_total = previous_skip;
		}
	}
	k_mutex_unlock(&lock);
	return err;
}

int meter_set_setting(enum meter_setting setting, uint16_t value)
{
	uint16_t *field;
	switch (setting) {
	case LITRES_PER_CYCLE: field = &state.litres_per_cycle; break;
	case COLD_CLOSED_PERCENT: field = &state.closed_percent[COLD]; break;
	case HOT_CLOSED_PERCENT: field = &state.closed_percent[HOT]; break;
	default: return -EINVAL;
	}
	bool percentage = setting == COLD_CLOSED_PERCENT || setting == HOT_CLOSED_PERCENT;
	if (percentage ? value > 100 : value == 0) {
		return -EINVAL;
	}
	k_mutex_lock(&lock, K_FOREVER);
	int err = storage_status;
	uint16_t previous = *field;
	if (!err && value != previous) {
		*field = value;
		err = save();
		if (err) {
			*field = previous;
		}
	}
	k_mutex_unlock(&lock);
	return err;
}

int meter_set_timeout_seconds(uint32_t seconds)
{
	if (!seconds || seconds > MAX_TIMEOUT_SECONDS) {
		return -EINVAL;
	}
	k_mutex_lock(&lock, K_FOREVER);
	int err = storage_status;
	uint32_t previous = state.session_timeout_seconds;
	if (!err && seconds != previous) {
		int64_t now = k_uptime_get();
		state.session_timeout_seconds = seconds;
		err = save();
		if (err) {
			state.session_timeout_seconds = previous;
		} else if (deadline) {
			if (now < deadline) {
				deadline += ((int64_t)seconds - previous) * 1000;
			}
			k_work_reschedule(&service_work, K_MSEC(MAX(0, deadline - k_uptime_get())));
		}
	}
	k_mutex_unlock(&lock);
	return err;
}

static void input_changed(struct input_event *event, void *unused)
{
	if (event->code == INPUT_BTN_2) {
		radio_button(event->value != 0);
		return;
	}
	if (storage_status || (event->code != INPUT_BTN_0 && event->code != INPUT_BTN_1)) {
		return;
	}
	enum meter_channel channel = event->code == INPUT_BTN_0 ? HOT : COLD;
	k_mutex_lock(&lock, K_FOREVER);
	int64_t now = k_uptime_get();
	if (deadline && now >= deadline) {
		close_session();
	}
	struct meter_cycle *cycle = &state.cycle[channel];
	bool completed = event->value && cycle->anchored && cycle->litres;
	if (!event->value) {
		cycle->litres = state.litres_per_cycle;
		cycle->closed_percent = state.closed_percent[channel];
		state.active_cl[channel] += (uint32_t)cycle->litres * cycle->closed_percent;
	} else {
		uint16_t litres = cycle->litres;
		state.active_cl[channel] += (uint32_t)litres * (100 - cycle->closed_percent);
		if (completed) {
			state.active[channel] += litres;
			if (state.dial[channel].calibration_id && !cycle->skip_calibrated_total) {
				state.dial[channel].pulses++;
				state.dial[channel].consumed_litres += litres;
			}
		}
		*cycle = (struct meter_cycle){.anchored = true};
	}
	state.session_active = true;
	int64_t timeout_ms = 1000LL * state.session_timeout_seconds;
	deadline = now + timeout_ms;
	int err = save();
	if (!err) {
		k_work_reschedule(&service_work, K_MSEC(timeout_ms));
	}
	uint64_t cold_cl = state.active_cl[COLD], hot_cl = state.active_cl[HOT];
	k_mutex_unlock(&lock);

	if (!err && power_booted_on_usb()) {
		char cold[24], hot[24];
		meter_format_session_litres(cold, sizeof(cold), cold_cl);
		meter_format_session_litres(hot, sizeof(hot), hot_cl);
		printk("%s %s | session: cold %s L, hot %s L | full cycles +%u\n",
		       channel == HOT ? "Hot" : "Cold", event->value ? "closed" : "opened",
		       cold, hot, completed ? 1U : 0U);
	}
}

INPUT_CALLBACK_DEFINE(WATER_METERS, input_changed, NULL);

int meter_parse_reading(const char *text, uint32_t *litres)
{
	uint64_t value = 0;
	if (*text < '0' || *text > '9') {
		return -EINVAL;
	}
	while (*text >= '0' && *text <= '9') {
		value = value * 10 + (*text++ - '0');
		if (value > UINT32_MAX / 1000) {
			return -ERANGE;
		}
	}
	value *= 1000;
	if (*text == '.') {
		text++;
		for (int scale = 100; scale && *text >= '0' && *text <= '9'; scale /= 10) {
			value += (*text++ - '0') * scale;
		}
	}
	if (*text || value > UINT32_MAX) {
		return -EINVAL;
	}
	*litres = value;
	return 0;
}

static int cmd_meters(const struct shell *shell, size_t argc, char **argv)
{
	struct meter_state snap;
	int err = meter_snapshot(&snap);
	if (err || !device_is_ready(WATER_METERS)) {
		shell_error(shell, "Meter storage or inputs unavailable");
		return err ? err : -ENODEV;
	}
	if (argc == 3) {
		enum meter_channel ch;
		uint32_t litres;
		if (!strcmp(argv[1], "hot")) {
			ch = HOT;
		} else if (!strcmp(argv[1], "cold")) {
			ch = COLD;
		} else {
			return -EINVAL;
		}
		err = meter_parse_reading(argv[2], &litres);
		if (!err) {
			err = meter_calibrate(ch, litres, snap.dial[ch].calibration_id + 1);
		}
		if (err || (err = meter_snapshot(&snap))) {
			shell_error(shell, "Calibration failed (%d)", err);
			return err;
		}
	} else if (argc != 1) {
		return -EINVAL;
	}
	for (int i = 0; i < METER_COUNT; i++) {
		const struct dial *d = &snap.dial[i];
		const char *name = i == HOT ? "Hot" : "Cold";
		if (d->calibration_id) {
			shell_print(shell, "%s: %u full cycles, %llu L", name,
				    d->pulses, (unsigned long long)meter_litres(d));
		} else {
			shell_print(shell, "%s: uncalibrated", name);
		}
	}
	if (snap.session_active || snap.has_last_session) {
		const uint64_t *amounts = snap.session_active ? snap.active_cl : snap.last_cl;
		char cold[24], hot[24];
		meter_format_session_litres(cold, sizeof(cold), amounts[COLD]);
		meter_format_session_litres(hot, sizeof(hot), amounts[HOT]);
		shell_print(shell, "%s: cold %s L, hot %s L",
			    snap.session_active ? "Current session" : "Session complete", cold, hot);
	} else {
		shell_print(shell, "No session yet");
	}
	shell_print(shell, "Last session with full cycles: cold %u L, hot %u L. Zigbee: %s",
		    snap.last[COLD], snap.last[HOT], radio_status());
	return 0;
}

SHELL_CMD_ARG_REGISTER(meters, NULL, "meters [hot|cold <reading in m3>]", cmd_meters, 1, 2);
