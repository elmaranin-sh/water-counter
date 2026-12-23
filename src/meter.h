#ifndef WATER_METER_H
#define WATER_METER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum meter_channel { COLD, HOT, METER_COUNT };

struct dial {
	uint32_t pulses;
	uint64_t consumed_litres;
	uint32_t anchor_litres;
	uint32_t calibration_id;
};

struct meter_cycle {
	uint16_t litres;
	uint16_t closed_percent;
	bool anchored;
	bool skip_calibrated_total;
};

struct meter_state {
	uint32_t version;
	struct dial dial[METER_COUNT];
	uint32_t active[METER_COUNT];
	uint32_t last[METER_COUNT];
	uint64_t active_cl[METER_COUNT], last_cl[METER_COUNT];
	struct meter_cycle cycle[METER_COUNT];
	uint16_t closed_percent[METER_COUNT];
	bool session_active, has_last_session;
	uint16_t litres_per_cycle;
	uint32_t session_timeout_seconds;
	uint32_t checksum;
};

void meter_format_session_litres(char *text, size_t size, uint64_t cl);
uint64_t meter_litres(const struct dial *dial);
int meter_snapshot(struct meter_state *out);
int journal_request_network_reset(void);
int journal_take_network_reset(void);
int journal_read_tx_power(int8_t *dbm);
int journal_save_tx_power(int8_t dbm);
int meter_parse_reading(const char *text, uint32_t *litres);
enum meter_setting { LITRES_PER_CYCLE, COLD_CLOSED_PERCENT, HOT_CLOSED_PERCENT };
int meter_set_timeout_seconds(uint32_t seconds);
int meter_set_setting(enum meter_setting setting, uint16_t value);
int meter_calibrate(enum meter_channel channel, uint32_t litres, uint32_t request_id);
void display_request(void);
void schedule_display_error_led_off(void);
void radio_start(void);
void radio_changed(void);
void radio_button(bool pressed);
const char *radio_status(void);
void clock_sync_local(uint32_t seconds);
void clock_text(char *text, size_t size);
int battery_sample(void);
int battery_percent(int mv);
int battery_millivolts(void);

#endif
