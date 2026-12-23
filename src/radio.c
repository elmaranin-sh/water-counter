#include <errno.h>
#include <string.h>
#include <zephyr/app_version.h>
#include <zephyr/bindesc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/reboot.h>
#include <zboss_api.h>
#include <zb_diag_core_watchdog.h>
#include "beacons.h"
#include <zb_nrf_platform.h>
#include <zigbee/zigbee_app_utils.h>
#include <zigbee/zigbee_error_handler.h>
#ifdef CONFIG_ZIGBEE_FOTA
#include <zephyr/dfu/mcuboot.h>
#include <zigbee/zigbee_fota.h>
#endif
#include "meter.h"

LOG_MODULE_REGISTER(water_radio);

#define COLD_EP 1
#define HOT_EP 2
#define DEVICE_EP 3
#define DEVICE_CLUSTER 0xfc11
#define WATER_CLUSTER 0xfc10
#define READ ZB_ZCL_ATTR_ACCESS_READ_ONLY
#define REPORT (READ | ZB_ZCL_ATTR_ACCESS_REPORTING)
#define SERVER ZB_ZCL_CLUSTER_SERVER_ROLE
#define CLIENT ZB_ZCL_CLUSTER_CLIENT_ROLE
#define ATTR(id, type, access, ptr) {id, type, access, ZB_ZCL_NON_MANUFACTURER_SPECIFIC, ptr}

#ifdef CONFIG_ZIGBEE_FOTA
#define FIRMWARE_VERSION CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION
#elif APP_TWEAK
#define FIRMWARE_VERSION APP_VERSION_EXTENDED_STRING
#else
#define FIRMWARE_VERSION APP_VERSION_STRING
#endif

BUILD_ASSERT(sizeof(FIRMWARE_VERSION) - 1 <= 16, "Zigbee Software Build ID supports up to 16 characters");
static struct {
	uint8_t length;
	char text[sizeof(FIRMWARE_VERSION)];
} software_build_id = {sizeof(FIRMWARE_VERSION) - 1, FIRMWARE_VERSION};

static uint8_t version = ZB_ZCL_VERSION, power = 3;
static uint8_t manufacturer[] = "\x03" "DIY";
static uint8_t model[] = "\x0e" "XIAO-WaterDual";
static uint8_t date_code[1 + 8];
ZB_ZCL_START_DECLARE_ATTRIB_LIST(basic_attrs)
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_BASIC_ZCL_VERSION_ID, &version)
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, manufacturer)
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, model)
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_BASIC_DATE_CODE_ID, date_code)
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_BASIC_POWER_SOURCE_ID, &power)
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_BASIC_SW_BUILD_ID, &software_build_id)
ZB_ZCL_FINISH_DECLARE_ATTRIB_LIST;

static uint8_t battery = 0xff;
ZB_ZCL_START_DECLARE_ATTRIB_LIST(power_attrs)
	ATTR(0x20, ZB_ZCL_ATTR_TYPE_U8, REPORT, &battery),
ZB_ZCL_FINISH_DECLARE_ATTRIB_LIST;

static zb_uint48_t totals[METER_COUNT] = {
	[COLD] = {.low = UINT32_MAX, .high = UINT16_MAX},
	[HOT] = {.low = UINT32_MAX, .high = UINT16_MAX},
};
static uint8_t unit = 1, format = 0x43, device_type = 2, status;
static zb_uint24_t multiplier = {.low = 1}, divisor = {.low = 1000};
#define METER_ATTRS(name, channel) \
	ZB_ZCL_START_DECLARE_ATTRIB_LIST(name) \
	ATTR(0, ZB_ZCL_ATTR_TYPE_U48, REPORT, &totals[channel]), \
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_METERING_STATUS_ID, &status) \
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_METERING_UNIT_OF_MEASURE_ID, &unit) \
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_METERING_MULTIPLIER_ID, &multiplier) \
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_METERING_DIVISOR_ID, &divisor) \
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_METERING_SUMMATION_FORMATTING_ID, &format) \
	ZB_ZCL_SET_ATTR_DESC(ZB_ZCL_ATTR_METERING_METERING_DEVICE_TYPE_ID, &device_type) \
	ZB_ZCL_FINISH_DECLARE_ATTRIB_LIST

METER_ATTRS(cold_attrs, COLD);
METER_ATTRS(hot_attrs, HOT);

static uint32_t last[METER_COUNT] = {UINT32_MAX, UINT32_MAX};
static uint32_t last_total = UINT32_MAX;
static uint16_t battery_centivolts = UINT16_MAX;
static uint32_t calibration_ids[METER_COUNT], pulse_counts[METER_COUNT];
enum { LAST_LITRES, REVISION, PULSES };
#define WATER_ATTRS(name, channel) \
	ZB_ZCL_START_DECLARE_ATTRIB_LIST(name) \
	ATTR(LAST_LITRES, ZB_ZCL_ATTR_TYPE_U32, REPORT, &last[channel]), \
	ATTR(REVISION, ZB_ZCL_ATTR_TYPE_U32, READ, &calibration_ids[channel]), \
	ATTR(PULSES, ZB_ZCL_ATTR_TYPE_U32, REPORT, &pulse_counts[channel]), \
	ZB_ZCL_FINISH_DECLARE_ATTRIB_LIST

WATER_ATTRS(cold_water_attrs, COLD);
WATER_ATTRS(hot_water_attrs, HOT);
enum { LAST_TOTAL, BATTERY_CENTIVOLTS, SESSION_MINUTES_ATTR = 3, CYCLE_LITRES_ATTR, COLD_PERCENT_ATTR, HOT_PERCENT_ATTR,
       SESSION_SECONDS_ATTR, TX_POWER_ATTR };
#define DEFAULT_TX_DBM 8
static int8_t tx_dbm = DEFAULT_TX_DBM;
static void device_cluster_init(void);
static uint32_t session_seconds;
static uint16_t cycle_litres, session_minutes, closed_percent[METER_COUNT];
ZB_ZCL_START_DECLARE_ATTRIB_LIST(device_attrs)
	ATTR(LAST_TOTAL, ZB_ZCL_ATTR_TYPE_U32, REPORT, &last_total),
	ATTR(BATTERY_CENTIVOLTS, ZB_ZCL_ATTR_TYPE_U16, REPORT, &battery_centivolts),
	ATTR(CYCLE_LITRES_ATTR, ZB_ZCL_ATTR_TYPE_U16, READ, &cycle_litres),
	ATTR(COLD_PERCENT_ATTR, ZB_ZCL_ATTR_TYPE_U16, READ, &closed_percent[COLD]),
	ATTR(HOT_PERCENT_ATTR, ZB_ZCL_ATTR_TYPE_U16, READ, &closed_percent[HOT]),
	ATTR(SESSION_MINUTES_ATTR, ZB_ZCL_ATTR_TYPE_U16, READ, &session_minutes),
	ATTR(SESSION_SECONDS_ATTR, ZB_ZCL_ATTR_TYPE_U32, READ, &session_seconds),
	ATTR(TX_POWER_ATTR, ZB_ZCL_ATTR_TYPE_S8,
	     ZB_ZCL_ATTR_ACCESS_READ_WRITE | ZB_ZCL_ATTR_ACCESS_REPORTING, &tx_dbm),
ZB_ZCL_FINISH_DECLARE_ATTRIB_LIST;

#define IN_CLUSTER(id, attrs) {id, ARRAY_SIZE(attrs), attrs, SERVER, ZB_ZCL_MANUF_CODE_INVALID, NULL}

static zb_zcl_cluster_desc_t cold_clusters[] = {
	IN_CLUSTER(ZB_ZCL_CLUSTER_ID_METERING, cold_attrs),
	IN_CLUSTER(WATER_CLUSTER, cold_water_attrs),
};
static zb_zcl_cluster_desc_t hot_clusters[] = {
	IN_CLUSTER(ZB_ZCL_CLUSTER_ID_METERING, hot_attrs),
	IN_CLUSTER(WATER_CLUSTER, hot_water_attrs),
};
static zb_zcl_cluster_desc_t device_clusters[] = {
	IN_CLUSTER(ZB_ZCL_CLUSTER_ID_BASIC, basic_attrs),
	IN_CLUSTER(ZB_ZCL_CLUSTER_ID_POWER_CONFIG, power_attrs),
	{DEVICE_CLUSTER, ARRAY_SIZE(device_attrs), device_attrs, SERVER,
	 ZB_ZCL_MANUF_CODE_INVALID, device_cluster_init},
	{ZB_ZCL_CLUSTER_ID_TIME, 0, NULL, CLIENT, ZB_ZCL_MANUF_CODE_INVALID, NULL},
};

ZB_DECLARE_SIMPLE_DESC(2, 0);
#define METER_DESC(ep) {ep, ZB_AF_HA_PROFILE_ID, 0x0053, 0, 0, 2, 0, \
	{ZB_ZCL_CLUSTER_ID_METERING, WATER_CLUSTER}}
static ZB_AF_SIMPLE_DESC_TYPE(2, 0) cold_desc = METER_DESC(COLD_EP);
static ZB_AF_SIMPLE_DESC_TYPE(2, 0) hot_desc = METER_DESC(HOT_EP);
ZB_DECLARE_SIMPLE_DESC(3, 1);
static ZB_AF_SIMPLE_DESC_TYPE(3, 1) device_desc = {
	DEVICE_EP, ZB_AF_HA_PROFILE_ID, ZB_HA_SIMPLE_SENSOR_DEVICE_ID, 0, 0, 3, 1,
	{ZB_ZCL_CLUSTER_ID_BASIC, ZB_ZCL_CLUSTER_ID_POWER_CONFIG, DEVICE_CLUSTER, ZB_ZCL_CLUSTER_ID_TIME}
};
/* Each meter reports its total, metering status, last session and pulse count. */
#define METER_REPORT_COUNT 4
ZBOSS_DEVICE_DECLARE_REPORTING_CTX(cold_reports, METER_REPORT_COUNT);
ZBOSS_DEVICE_DECLARE_REPORTING_CTX(hot_reports, METER_REPORT_COUNT);
ZBOSS_DEVICE_DECLARE_REPORTING_CTX(device_reports, 4);
ZB_AF_DECLARE_ENDPOINT_DESC(cold_ep, COLD_EP, ZB_AF_HA_PROFILE_ID, 0, NULL,
	ARRAY_SIZE(cold_clusters), cold_clusters, (zb_af_simple_desc_1_1_t *)&cold_desc,
	ARRAY_SIZE(cold_reports), cold_reports, 0, NULL);
ZB_AF_DECLARE_ENDPOINT_DESC(hot_ep, HOT_EP, ZB_AF_HA_PROFILE_ID, 0, NULL,
	ARRAY_SIZE(hot_clusters), hot_clusters, (zb_af_simple_desc_1_1_t *)&hot_desc,
	ARRAY_SIZE(hot_reports), hot_reports, 0, NULL);
ZB_AF_DECLARE_ENDPOINT_DESC(device_ep, DEVICE_EP, ZB_AF_HA_PROFILE_ID, 0, NULL,
	ARRAY_SIZE(device_clusters), device_clusters, (zb_af_simple_desc_1_1_t *)&device_desc,
	ARRAY_SIZE(device_reports), device_reports, 0, NULL);
#ifdef CONFIG_ZIGBEE_FOTA
extern zb_af_endpoint_desc_t zigbee_fota_client_ep;
ZBOSS_DECLARE_DEVICE_CTX_4_EP(meter_ctx, cold_ep, hot_ep, device_ep, zigbee_fota_client_ep);

static void ota_event(const struct zigbee_fota_evt *event)
{
	if (event->id == ZIGBEE_FOTA_EVT_FINISHED) {
		sys_reboot(SYS_REBOOT_COLD);
	} else if (event->id == ZIGBEE_FOTA_EVT_ERROR) {
		printk("Zigbee firmware download failed\n");
	}
}

static void ota_command(zb_cb_param_t param)
{
	zb_bufid_t buf = (zb_bufid_t)param;
	zb_zcl_device_callback_param_t *cb = ZB_BUF_GET_PARAM(buf, zb_zcl_device_callback_param_t);

	if (cb->device_cb_id == ZB_ZCL_OTA_UPGRADE_VALUE_CB_ID) {
		zigbee_fota_zcl_cb(buf);
	} else {
		cb->status = RET_NOT_IMPLEMENTED;
	}
}

static void confirm_meter_image(void)
{
	struct meter_state state;

	if (!boot_is_img_confirmed() && meter_snapshot(&state) == 0) {
		int err = boot_write_img_confirmed();
		if (err) {
			printk("Firmware confirmation failed (%d)\n", err);
		}
	}
}
#else
ZBOSS_DECLARE_DEVICE_CTX_3_EP(meter_ctx, cold_ep, hot_ep, device_ep);
#endif

enum network_state { OFFLINE, PAIRING, REJOINING, JOINED, LEAVING, RESET_PENDING };
static atomic_t started, ready, network;
static unsigned int last_signal, attempts;
static int last_result;
static unsigned int rejoin_delay_s;
static enum { REJOIN_NORMAL, REJOIN_TC_NEXT, REJOIN_TC_ACTIVE } rejoin_mode;
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static int64_t pressed_at;
static bool pressed;
static atomic_t reset_armed;

const char *radio_status(void)
{
	static const char *const labels[] = {
		[OFFLINE] = "offline", [PAIRING] = "pairing",
		[REJOINING] = "rejoining", [JOINED] = "joined",
		[LEAVING] = "leaving",
		[RESET_PENDING] = "reset pending",
	};
	return labels[atomic_get(&network)];
}

static bool refresh_pending;

static void refresh_attribute(uint8_t ep, uint16_t cluster, uint16_t attr)
{
	zb_zcl_reporting_info_t *info = zb_zcl_find_reporting_info(ep, cluster, SERVER, attr);
	if (!info || info->direction != ZB_ZCL_CONFIGURE_REPORTING_SEND_REPORT ||
	    info->u.send_info.max_interval == ZB_ZCL_REPORTING_NOT_NEEDED ||
	    ZB_ZCL_GET_REPORTING_FLAG(info, ZB_ZCL_REPORTING_STOP)) {
		return;
	}
	/* R23 check_delta_value() otherwise suppresses unchanged, already cached totals.
	 * Let the reporting engine enforce minimum intervals and use existing bindings.
	 */
	ZB_ZCL_SET_REPORTING_FLAG(info, ZB_ZCL_REPORT_IS_FIRST);
	zb_zcl_mark_attr_for_reporting(ep, cluster, SERVER, attr);
}

static void publish(zb_cb_param_t unused)
{
	int mv = battery_millivolts();
	uint16_t cv = mv > 0 ? DIV_ROUND_CLOSEST(mv, 10) : UINT16_MAX;
	uint8_t decivolts = mv > 0 ? (mv + 50) / 100 : 0xff;
	ZB_ZCL_SET_ATTRIBUTE(DEVICE_EP, DEVICE_CLUSTER, SERVER, BATTERY_CENTIVOLTS,
			     (uint8_t *)&cv, ZB_FALSE);
	ZB_ZCL_SET_ATTRIBUTE(DEVICE_EP, ZB_ZCL_CLUSTER_ID_POWER_CONFIG, SERVER, 0x20,
			     &decivolts, ZB_FALSE);

	struct meter_state s;
	if (meter_snapshot(&s)) {
		return;
	}
	cycle_litres = s.litres_per_cycle;
	closed_percent[COLD] = s.closed_percent[COLD];
	closed_percent[HOT] = s.closed_percent[HOT];
	session_seconds = s.session_timeout_seconds;
	session_minutes = DIV_ROUND_UP(session_seconds, 60U);
	const uint32_t *session = (s.active[COLD] || s.active[HOT]) ? s.active : s.last;
	bool has_cycles = session[COLD] || session[HOT];
	for (int i = 0; i < METER_COUNT; i++) {
		uint64_t l = s.dial[i].calibration_id ? meter_litres(&s.dial[i]) : UINT64_MAX;
		zb_uint48_t value = {.low = (uint32_t)l, .high = (uint16_t)(l >> 32)};
		if (totals[i].low != value.low || totals[i].high != value.high) {
			ZB_ZCL_SET_ATTRIBUTE(i + 1, ZB_ZCL_CLUSTER_ID_METERING, SERVER, 0,
					     (uint8_t *)&value, ZB_FALSE);
		}
		calibration_ids[i] = s.dial[i].calibration_id;
		if (pulse_counts[i] != s.dial[i].pulses) {
			ZB_ZCL_SET_ATTRIBUTE(i + 1, WATER_CLUSTER, SERVER, PULSES,
					     (uint8_t *)&s.dial[i].pulses, ZB_FALSE);
		}
		uint32_t amount = has_cycles ? session[i] : UINT32_MAX;
		if (last[i] != amount) {
			ZB_ZCL_SET_ATTRIBUTE(i + 1, WATER_CLUSTER, SERVER, LAST_LITRES, (uint8_t *)&amount, ZB_FALSE);
		}
	}
	uint32_t combined = has_cycles ? session[COLD] + session[HOT] : UINT32_MAX;
	if (last_total != combined) {
		ZB_ZCL_SET_ATTRIBUTE(DEVICE_EP, DEVICE_CLUSTER, SERVER, LAST_TOTAL, (uint8_t *)&combined, ZB_FALSE);
	}
	if (refresh_pending && atomic_get(&network) == JOINED && ZB_JOINED()) {
		refresh_pending = false;
		for (uint8_t ep = COLD_EP; ep <= HOT_EP; ep++) {
			refresh_attribute(ep, ZB_ZCL_CLUSTER_ID_METERING, 0);
			refresh_attribute(ep, WATER_CLUSTER, PULSES);
			refresh_attribute(ep, WATER_CLUSTER, LAST_LITRES);
		}
		refresh_attribute(DEVICE_EP, DEVICE_CLUSTER, LAST_TOTAL);
		refresh_attribute(DEVICE_EP, DEVICE_CLUSTER, TX_POWER_ATTR);
		refresh_attribute(DEVICE_EP, DEVICE_CLUSTER, BATTERY_CENTIVOLTS);
		refresh_attribute(DEVICE_EP, ZB_ZCL_CLUSTER_ID_POWER_CONFIG, 0x20);
	}
}

static void schedule_publish(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(publish_work, schedule_publish);

static void schedule_publish(struct k_work *work)
{
	if (zigbee_schedule_callback(publish, 0) != RET_OK) {
		k_work_reschedule(&publish_work, K_MSEC(100));
	}
}

void radio_changed(void)
{
	if (atomic_get(&ready)) {
		k_work_schedule(&publish_work, K_NO_WAIT);
	}
}

static void read_time(zb_cb_param_t buf)
{
	uint8_t *ptr;
	zb_uint16_t coordinator = 0;
	ZB_ZCL_GENERAL_INIT_READ_ATTR_REQ(buf, ptr, ZB_ZCL_DISABLE_DEFAULT_RESPONSE);
	ZB_ZCL_GENERAL_ADD_ID_READ_ATTR_REQ(ptr, 7);
	ZB_ZCL_GENERAL_SEND_READ_ATTR_REQ(buf, ptr, coordinator, ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
					  1, DEVICE_EP, ZB_AF_HA_PROFILE_ID, ZB_ZCL_CLUSTER_ID_TIME, NULL);
}

static void request_time(zb_cb_param_t unused)
{
	if (ZB_JOINED()) {
		zb_buf_get_out_delayed(read_time);
		ZB_SCHEDULE_APP_ALARM(request_time, 0, ZB_TIME_ONE_SECOND * 3600U);
	}
}

static zb_uint8_t handle_command(zb_cb_param_t buf)
{
	zb_zcl_parsed_hdr_t hdr = *ZB_BUF_GET_PARAM(buf, zb_zcl_parsed_hdr_t);
	if (ZB_ZCL_PARSED_HDR_SHORT_DATA(&hdr).source.addr_type != ZB_ZCL_ADDR_TYPE_SHORT ||
	    ZB_ZCL_PARSED_HDR_SHORT_DATA(&hdr).source.u.short_addr != 0) {
		return ZB_FALSE;
	}
	uint8_t *p = zb_buf_begin(buf);
	size_t len = zb_buf_len(buf);
	uint8_t ep = ZB_ZCL_PARSED_HDR_SHORT_DATA(&hdr).dst_endpoint;
	if (ep == DEVICE_EP && hdr.cluster_id == ZB_ZCL_CLUSTER_ID_TIME && hdr.is_common_command &&
	    hdr.cmd_id == ZB_ZCL_CMD_READ_ATTRIB_RESP && hdr.cmd_direction == ZB_ZCL_FRAME_DIRECTION_TO_CLI) {
		if (len == 8 && sys_get_le16(p) == 7 && p[2] == 0 &&
		    p[3] == ZB_ZCL_ATTR_TYPE_U32 && sys_get_le32(p + 4) != UINT32_MAX) {
			clock_sync_local(sys_get_le32(p + 4));
		}
		zb_buf_free(buf);
		return ZB_TRUE;
	}
	bool meter_command = (ep == COLD_EP || ep == HOT_EP) && hdr.cluster_id == WATER_CLUSTER;
	bool device_command = ep == DEVICE_EP && hdr.cluster_id == DEVICE_CLUSTER;
	if ((!meter_command && !device_command) || hdr.is_common_command ||
	    hdr.cmd_direction != ZB_ZCL_FRAME_DIRECTION_TO_SRV) {
		return ZB_FALSE;
	}
	zb_zcl_status_t result = ZB_ZCL_STATUS_INVALID_FIELD;
	if (meter_command && hdr.cmd_id == 0 && len == 8) {
		int err = meter_calibrate(ep == COLD_EP ? COLD : HOT, sys_get_le32(p), sys_get_le32(p + 4));
		result = !err ? ZB_ZCL_STATUS_SUCCESS : ZB_ZCL_STATUS_INVALID_VALUE;
		if (!err) {
			publish(0);
		}
	} else if (device_command && hdr.cmd_id >= 4 && hdr.cmd_id <= 6 && len == 2) {
		static const enum meter_setting settings[] = {
			LITRES_PER_CYCLE, COLD_CLOSED_PERCENT, HOT_CLOSED_PERCENT,
		};
		int err = meter_set_setting(settings[hdr.cmd_id - 4], sys_get_le16(p));
		result = err ? ZB_ZCL_STATUS_INVALID_VALUE : ZB_ZCL_STATUS_SUCCESS;
		if (!err) {
			publish(0);
		}
	} else if (device_command && ((hdr.cmd_id == 7 && len == 4) || (hdr.cmd_id == 3 && len == 2))) {
		uint32_t seconds = hdr.cmd_id == 7 ? sys_get_le32(p) : 60U * sys_get_le16(p);
		int err = meter_set_timeout_seconds(seconds);
		result = err ? ZB_ZCL_STATUS_INVALID_VALUE : ZB_ZCL_STATUS_SUCCESS;
		if (!err) {
			publish(0);
		}
	} else if (device_command && hdr.cmd_id == 1 && len == 4 && sys_get_le32(p) != UINT32_MAX) {
		clock_sync_local(sys_get_le32(p));
		result = ZB_ZCL_STATUS_SUCCESS;
	}
	zb_zcl_send_default_handler(buf, &hdr, result);
	return ZB_TRUE;
}

static void feedback(struct k_work *work)
{
	gpio_pin_set_dt(&led, atomic_get(&reset_armed));
}
static K_WORK_DELAYABLE_DEFINE(led_work, feedback);

static void arm_reset(struct k_work *work)
{
	atomic_set(&reset_armed, 1);
	k_work_reschedule(&led_work, K_NO_WAIT);
}
static K_WORK_DELAYABLE_DEFINE(hold_work, arm_reset);

static void rejoin(zb_cb_param_t unused);
static void remove_network(zb_cb_param_t unused);

static void queue_network_action(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(rejoin_work, queue_network_action);
static K_WORK_DELAYABLE_DEFINE(remove_work, queue_network_action);

static void queue_network_action(struct k_work *work)
{
	struct k_work_delayable *request = k_work_delayable_from_work(work);
	zb_callback_t action = request == &remove_work ? remove_network : rejoin;

	if (zigbee_schedule_callback(action, 0) != RET_OK) {
		k_work_reschedule(request, K_SECONDS(1));
	}
}

/* Keep one owner for commissioning. The kernel deadline also runs when the
 * stack callback never executes. No timeout ever clears network credentials.
 */
enum operation { IDLE, STARTUP, STEERING, TC_REJOIN, CANCELLING };
static atomic_t operation;
static int64_t operation_started;

static void cancel_attempt(zb_cb_param_t unused)
{
	if (atomic_get(&operation) != CANCELLING) {
		return;
	}
	zb_bufid_t buf = zb_buf_get_out();
	if (buf) {
		bdb_cancel_joining(buf);
	}
}

static void commissioning_expired(struct k_timer *timer)
{
	atomic_val_t active = atomic_get(&operation);
	if (active == IDLE) {
		return;
	}
	if (active == CANCELLING) {
		/* No cancellation or completion in the grace period. Recover a stuck
		 * stack without starting a second scan or touching the meter journal.
		 */
		sys_reboot(SYS_REBOOT_COLD);
		return;
	}
	if (atomic_cas(&operation, active, CANCELLING)) {
		k_timer_start(timer, K_SECONDS(30), K_NO_WAIT);
		/* bdb_cancel_joining only supports steering. Allow other operations
		 * the same grace period to deliver a delayed completion.
		 */
		if (active == STEERING) {
			zigbee_schedule_callback(cancel_attempt, 0);
		}
	}
}

static K_TIMER_DEFINE(commissioning_timer, commissioning_expired, NULL);

static void begin_attempt(enum operation next)
{
	operation_started = k_uptime_get();
	atomic_set(&operation, next);
	k_timer_start(&commissioning_timer, K_MINUTES(10), K_NO_WAIT);
}

static void end_attempt(void)
{
	atomic_clear(&operation);
	k_timer_stop(&commissioning_timer);
}

static void schedule_rejoin(unsigned int delay_s)
{
	rejoin_delay_s = delay_s;
	k_work_reschedule(&rejoin_work, K_SECONDS(delay_s));
}

static void set_network_state(enum network_state state)
{
	if (atomic_set(&network, state) == state) {
		return;
	}
	end_attempt();
	k_work_cancel_delayable(&rejoin_work);
	rejoin_delay_s = 0;
	rejoin_mode = REJOIN_NORMAL;
	ZB_SCHEDULE_APP_ALARM_CANCEL(request_time, 0);
	if (state == JOINED) {
		refresh_pending = true;
		/* Joining restores the stack default poll interval. */
		zb_zdo_pim_set_long_poll_interval(1000);
		gpio_pin_set_dt(&led, 1);
		k_work_reschedule(&led_work, K_SECONDS(1));
		request_time(0);
	}
	display_request();
}

static void rejoin(zb_cb_param_t unused)
{
	enum network_state state = atomic_get(&network);
	if (atomic_get(&operation) != IDLE || !rejoin_delay_s ||
	    (state != REJOINING && state != PAIRING)) {
		return;
	}
	if (state == REJOINING && zb_bdb_is_factory_new()) {
		/* A meter that lost its credentials must not join an unrelated network. */
		set_network_state(OFFLINE);
		return;
	}
	if (rejoin_mode == REJOIN_TC_NEXT) {
		rejoin_mode = REJOIN_TC_ACTIVE;
		attempts++;
		printk("Zigbee: trying Trust Center rejoin\n");
		rejoin_delay_s = 300;
		begin_attempt(TC_REJOIN);
		zb_bdb_initiate_tc_rejoin(ZB_UNDEFINED_BUFFER);
		return;
	}
	rejoin_mode = REJOIN_NORMAL;
	begin_attempt(STEERING);
	if (!bdb_start_top_level_commissioning(ZB_BDB_NETWORK_STEERING)) {
		end_attempt();
		printk("Zigbee: commissioning busy, retrying in %u s\n", rejoin_delay_s);
		schedule_rejoin(rejoin_delay_s);
		return;
	}
	attempts++;
	if (state == PAIRING) {
		gpio_pin_set_dt(&led, 1);
		k_work_reschedule(&led_work, K_MSEC(300));
	}
	rejoin_delay_s = MIN(rejoin_delay_s * 2, state == PAIRING ? 60U : 300U);
}

static void remove_network(zb_cb_param_t unused)
{
	if (atomic_get(&network) == LEAVING || atomic_get(&network) == RESET_PENDING) {
		return;
	}
	set_network_state(LEAVING);
	zb_bdb_reset_via_local_action(0);
}

/* ZBOSS owns this state. Use one buffer for the full set/readback sequence.
 * The persistent value stays unchanged until all scan channels agree. */
static zb_bufid_t startup_signal;
static int8_t committed_dbm;
static bool applying_power;
static unsigned int power_failures;
static uint32_t verified_channels;
static void apply_power(zb_cb_param_t unused);
static void channel_set(zb_cb_param_t buf);
static void channel_verified(zb_cb_param_t buf);

static void power_expired(struct k_timer *timer)
{
	/* A lost runtime callback leaves a partial channel map. Restore from NVS. */
	sys_reboot(SYS_REBOOT_COLD);
}
static K_TIMER_DEFINE(power_deadline, power_expired, NULL);

static bool valid_power(int dbm)
{
	return dbm >= -8 && dbm <= 8 && dbm % 4 == 0;
}

static void print_tx_power(void)
{
	printk("TX power %d dBm, committed %d dBm, verified mask 0x%08x, %s\n",
	       tx_dbm, committed_dbm, verified_channels, applying_power ? "pending" : "ready");
}

static void power_failed(zb_bufid_t buf)
{
	if (buf) {
		zb_buf_free(buf);
	}
	printk("Zigbee: TX setup failed at mask 0x%08x\n", verified_channels);
	if (++power_failures >= 3 && !startup_signal) {
		/* Undo a partial change, including an unsuccessful NVS write. */
		if (tx_dbm == committed_dbm) {
			sys_reboot(SYS_REBOOT_COLD);
			return;
		}
		tx_dbm = committed_dbm;
		power_failures = 0;
	}
	/* The commissioning deadline also covers a stalled startup. */
	if (ZB_SCHEDULE_APP_ALARM(apply_power, 0, ZB_TIME_ONE_SECOND) != RET_OK) {
		sys_reboot(SYS_REBOOT_COLD);
	}
}

static void set_channel(zb_bufid_t buf, unsigned int channel)
{
	while (channel <= 26 && !(CONFIG_ZIGBEE_CHANNEL_MASK & BIT(channel))) {
		channel++;
	}
	if (channel <= 26) {
		zb_tx_power_params_t *p = zb_buf_initial_alloc(buf, sizeof(*p));
		p->page = ZB_CHANNEL_PAGE0_2_4_GHZ;
		p->channel = channel;
		p->tx_power = tx_dbm;
		p->cb = channel_set;
		if (ZB_SCHEDULE_APP_CALLBACK(zb_set_tx_power_async, buf) != RET_OK) {
			power_failed(buf);
		}
		return;
	}
	if (tx_dbm != committed_dbm && journal_save_tx_power(tx_dbm)) {
		power_failed(buf);
		return;
	}
	zb_buf_free(buf);
	committed_dbm = tx_dbm;
	k_timer_stop(&power_deadline);
	applying_power = false;
	print_tx_power();
	if (startup_signal) {
		zb_bufid_t signal = startup_signal;
		startup_signal = 0;
		zigbee_default_signal_handler(signal);
		zb_buf_free(signal);
		atomic_set(&started, 1);
	} else if (ZB_JOINED()) {
		refresh_attribute(DEVICE_EP, DEVICE_CLUSTER, TX_POWER_ATTR);
	}
}

static void channel_set(zb_cb_param_t buf)
{
	zb_tx_power_params_t *p = zb_buf_begin(buf);
	if (p->status != RET_OK) {
		power_failed(buf);
		return;
	}
	p->cb = channel_verified;
	p->tx_power = INT8_MIN;
	if (ZB_SCHEDULE_APP_CALLBACK(zb_get_tx_power_async, buf) != RET_OK) {
		power_failed(buf);
	}
}

static void channel_verified(zb_cb_param_t buf)
{
	zb_tx_power_params_t *p = zb_buf_begin(buf);
	if (p->status != RET_OK || p->tx_power != tx_dbm) {
		power_failed(buf);
		return;
	}
	verified_channels |= BIT(p->channel);
	set_channel(buf, p->channel + 1);
}

static void apply_power(zb_cb_param_t unused)
{
	verified_channels = 0;
	zb_bufid_t buf = zb_buf_get_out();
	if (buf) {
		set_channel(buf, 11);
	} else {
		power_failed(0);
	}
}

static zb_ret_t check_power(zb_uint16_t attr, zb_uint8_t ep, zb_uint8_t *value)
{
	if (attr == TX_POWER_ATTR && (applying_power || !valid_power((int8_t)*value))) {
		return RET_ERROR;
	}
	return RET_OK;
}

static void before_write(zb_uint8_t ep, zb_uint16_t attr, zb_uint8_t *value, zb_uint16_t manufacturer)
{
	if (attr == TX_POWER_ATTR && (int8_t)*value != tx_dbm) {
		/* R23 copies the value after this hook. */
		applying_power = true;
		power_failures = 0;
		k_timer_start(&power_deadline, K_SECONDS(30), K_NO_WAIT);
		if (ZB_SCHEDULE_APP_CALLBACK(apply_power, 0) != RET_OK) {
			power_failed(0);
		}
	}
}

static void device_cluster_init(void)
{
	ZB_ERROR_CHECK(zb_zcl_add_cluster_handlers(DEVICE_CLUSTER, SERVER, check_power,
						  before_write, NULL));
}

static void set_local_power(zb_cb_param_t index)
{
	/* Exercise the same validation, write hook and reporting as a ZCL write. */
	int8_t dbm = (int)index * 4 - 8;
	zb_zcl_status_t result = zb_zcl_set_attr_val(DEVICE_EP, DEVICE_CLUSTER, SERVER,
						    TX_POWER_ATTR, (uint8_t *)&dbm, ZB_TRUE);
	if (result != ZB_ZCL_STATUS_SUCCESS) {
		printk("Zigbee: TX write rejected (%d)\n", result);
	}
	print_tx_power();
}

static void print_network(zb_cb_param_t unused)
{
	printk("Zigbee: %s, factory new %d, joined %d, channel %u\n",
	       radio_status(), zb_bdb_is_factory_new(), ZB_JOINED(), zb_get_current_channel());
	printk("Last commissioning signal %u, result %d, retries %u, retry delay %u s\n",
	       last_signal, last_result, attempts, rejoin_delay_s);
	static const char *const operations[] = {"idle", "startup", "steering", "TC rejoin", "cancelling"};
	int active = atomic_get(&operation);
	printk("Operation %s, elapsed %lld s, mask 0x%08x, sleepy end device\n",
	       operations[active], active ? (k_uptime_get() - operation_started) / 1000 : 0LL,
	       CONFIG_ZIGBEE_CHANNEL_MASK);
	print_tx_power();
	print_beacons();
	if (atomic_get(&network) == JOINED && ZB_JOINED()) {
		zb_uint16_t parent = zb_nwk_get_parent();
		if (parent != ZB_UNKNOWN_SHORT_ADDR) {
			zb_uint8_t lqa = 0;
			zb_int8_t rssi = 0;
			zb_zdo_get_diag_data(parent, &lqa, &rssi);
			printk("Cached parent link at meter: LQA %u, RSSI %d dBm, age unknown\n",
			       lqa, rssi);
		}
	}
}

static int cmd_zigbee(const struct shell *shell, size_t argc, char **argv)
{
	zb_callback_t action;
	zb_cb_param_t param = 0;
	if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status"))) {
		shell_print(shell, "Firmware %s, uptime %lld s, state %s, started %d, ready %d",
			    FIRMWARE_VERSION, k_uptime_get() / 1000, radio_status(),
			    (int)atomic_get(&started), (int)atomic_get(&ready));
		action = print_network;
	} else if (argc == 3 && !strcmp(argv[1], "tx")) {
		static const char *const levels[] = {"-8", "-4", "0", "4", "8"};
		size_t i = 0;
		while (i < ARRAY_SIZE(levels) && strcmp(argv[2], levels[i])) {
			i++;
		}
		if (i == ARRAY_SIZE(levels)) {
			shell_error(shell, "Choose -8, -4, 0, 4 or 8 dBm.");
			return -EINVAL;
		}
		param = i;
		action = set_local_power;
	} else if (argc == 3 && !strcmp(argv[1], "forget") && !strcmp(argv[2], "confirm")) {
		action = remove_network;
	} else if (argc == 2 && !strcmp(argv[1], "restart")) {
		if (atomic_get(&network) == LEAVING) {
			shell_error(shell, "Wait for the network leave to complete.");
			return -EBUSY;
		}
		sys_reboot(SYS_REBOOT_COLD);
		return 0;
	} else {
		shell_error(shell, "Use zigbee status, tx <dBm>, restart or forget confirm.");
		return -EINVAL;
	}
	if (!atomic_get(&started) || zigbee_schedule_callback(action, param) != RET_OK) {
		shell_error(shell, "Zigbee unavailable or busy. Retry shortly.");
		return -EAGAIN;
	}
	if (action == remove_network) {
		shell_print(shell, "Removal requested. Check zigbee status before restarting.");
	}
	return 0;
}

SHELL_CMD_ARG_REGISTER(zigbee, NULL, "status | tx <dBm> | restart | forget confirm (erase pairing)", cmd_zigbee, 1, 2);

void radio_button(bool down)
{
	if (!atomic_get(&started)) {
		return;
	}
	if (down) {
		pressed_at = k_uptime_get();
		pressed = true;
		k_work_reschedule(&hold_work, K_SECONDS(10));
	} else if (pressed) {
		pressed = false;
		k_work_cancel_delayable(&hold_work);
		atomic_clear(&reset_armed);
		k_work_reschedule(&led_work, K_NO_WAIT);
		if (k_uptime_get() - pressed_at >= 10000) {
			k_work_reschedule(&remove_work, K_NO_WAIT);
		}
	}
}

static void handle_join_result(zb_zdo_app_signal_type_t sig, zb_ret_t result)
{
	last_signal = sig;
	last_result = result;
	atomic_set(&ready, 1);
	printk("Zigbee: signal %u, result %d, joined %d, factory new %d\n",
	       (unsigned int)sig, result, ZB_JOINED(), zb_bdb_is_factory_new());
	enum network_state state = atomic_get(&network);
	if (state == OFFLINE || state == LEAVING || state == RESET_PENDING) {
		return;
	}
	end_attempt();
	if (result == RET_OK && ZB_JOINED()) {
		set_network_state(JOINED);
#ifdef CONFIG_ZIGBEE_FOTA
		confirm_meter_image();
#endif
	} else if (state == JOINED) {
		set_network_state(REJOINING);
	} else if (rejoin_mode == REJOIN_TC_ACTIVE) {
		rejoin_mode = REJOIN_NORMAL;
	} else if (IS_ENABLED(CONFIG_ZIGBEE_TC_REJOIN_ENABLED) &&
		   state == REJOINING && result != RET_OK &&
		   sig != ZB_BDB_SIGNAL_TC_REJOIN_DONE && rejoin_delay_s > 120) {
		rejoin_mode = REJOIN_TC_NEXT;
	}
	if (atomic_get(&network) != JOINED) {
		schedule_rejoin(rejoin_delay_s ? rejoin_delay_s : 5);
	}
	publish(0);
}

void zboss_signal_handler(zb_cb_param_t buf)
{
	zb_zdo_app_signal_hdr_t *header;
	zb_zdo_app_signal_type_t sig = zb_get_app_signal(buf, &header);
	zb_ret_t result = ZB_GET_APP_SIGNAL_STATUS(buf);
	bool join_result = sig == ZB_BDB_SIGNAL_DEVICE_FIRST_START || sig == ZB_BDB_SIGNAL_DEVICE_REBOOT ||
			   sig == ZB_BDB_SIGNAL_STEERING || sig == ZB_BDB_SIGNAL_TC_REJOIN_DONE;
#ifdef CONFIG_ZIGBEE_FOTA
	zigbee_fota_signal_handler(buf);
#endif
	if (atomic_get(&network) == RESET_PENDING) {
		if (sig == ZB_COMMON_SIGNAL_CAN_SLEEP) {
			zigbee_default_signal_handler(buf);
		}
	} else if (sig == ZB_ZDO_SIGNAL_SKIP_STARTUP) {
		/* Nordic KRKNWK-22734: avoid a diagnostic wakeup every second. */
		(void)ZB_SCHEDULE_APP_ALARM_CANCEL(zb_diag_core_watchdog, ZB_ALARM_ANY_PARAM);
		set_network_state(zb_bdb_is_factory_new() ? PAIRING : REJOINING);
		begin_attempt(STARTUP);
		/* Hold the signal until every scan channel has been verified. */
		startup_signal = buf;
		applying_power = true;
		apply_power(0);
		return;
	} else if (sig == ZB_ZDO_SIGNAL_LEAVE) {
		if (result == RET_OK) {
			zb_zdo_signal_leave_params_t *leave = ZB_ZDO_SIGNAL_GET_PARAMS(header, zb_zdo_signal_leave_params_t);
			printk("Zigbee: left network, type %u\n", (unsigned int)leave->leave_type);
			if (leave->leave_type == ZB_NWK_LEAVE_TYPE_RESET) {
				set_network_state(OFFLINE);
			} else if (atomic_get(&network) == JOINED || atomic_get(&network) == LEAVING) {
				set_network_state(REJOINING);
			}
		} else if (atomic_get(&network) == LEAVING) {
			printk("Zigbee: leave failed, result %d\n", result);
			/* A disconnected device can fail its local leave. Only an explicit
			 * D7 hold or confirmed USB request can enter LEAVING.
			 */
			if (!ZB_JOINED() && !journal_request_network_reset()) {
				set_network_state(RESET_PENDING);
				printk("Zigbee: reset pending. Restart to clear Zigbee storage once.\n");
			} else {
				printk("Zigbee: reset not scheduled\n");
				set_network_state(ZB_JOINED() ? JOINED : REJOINING);
			}
		}
	} else if (join_result) {
		handle_join_result(sig, result);
	} else if (sig == ZB_BDB_SIGNAL_STEERING_CANCELLED) {
		if (atomic_get(&operation) == CANCELLING &&
		    (result == RET_OK || result == RET_INVALID_STATE)) {
			handle_join_result(sig, RET_ERROR);
		}
	} else {
		zigbee_default_signal_handler(buf);
		if (atomic_get(&network) == JOINED && (sig == ZB_NWK_SIGNAL_NO_ACTIVE_LINKS_LEFT || !ZB_JOINED())) {
			set_network_state(REJOINING);
		}
	}
	enum network_state state = atomic_get(&network);
	if (atomic_get(&operation) == IDLE && !rejoin_delay_s &&
	    (state == PAIRING || state == REJOINING)) {
		schedule_rejoin(5);
	}
	if (buf) {
		zb_buf_free(buf);
	}
}

static void retry_start(struct k_work *work)
{
	radio_start();
}
static K_WORK_DELAYABLE_DEFINE(start_work, retry_start);

void radio_start(void)
{
	int8_t saved;
	int err = journal_read_tx_power(&saved);
	if (err && err != -ENOENT && err != -EBADMSG) {
		printk("Zigbee: TX storage unavailable (%d)\n", err);
		k_work_reschedule(&start_work, K_SECONDS(10));
		return;
	}
	tx_dbm = committed_dbm = !err && valid_power(saved) ? saved : DEFAULT_TX_DBM;
	int reset = journal_take_network_reset();
	if (reset < 0) {
		printk("Zigbee: could not read or consume reset request (%d)\n", reset);
		k_work_reschedule(&start_work, K_SECONDS(10));
		return;
	} else if (reset == 1) {
		zigbee_erase_persistent_storage(ZB_TRUE);
	}
	ZB_ZCL_SET_STRING_VAL(date_code, BINDESC_GET_STR(build_date_string), sizeof(date_code) - 1);
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	ZB_AF_REGISTER_DEVICE_CTX(&meter_ctx);
	ZB_AF_SET_ENDPOINT_HANDLER(COLD_EP, handle_command);
	ZB_AF_SET_ENDPOINT_HANDLER(HOT_EP, handle_command);
	ZB_AF_SET_ENDPOINT_HANDLER(DEVICE_EP, handle_command);
#ifdef CONFIG_ZIGBEE_FOTA
	zigbee_fota_init(ota_event);
	ZB_ZCL_REGISTER_DEVICE_CB(ota_command);
#endif
	zigbee_configure_sleepy_behavior(true);
	begin_attempt(STARTUP);
	zigbee_enable();
}
