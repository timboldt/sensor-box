/*
 * sensor-box firmware (Zephyr) — environmental monitor for the
 * Adafruit ESP32-C6 Feather.
 *
 * SPDX-License-Identifier: MIT
 *
 * Reads every sensor on the box each REPORT_EVERY_TICKS:
 *   - BME280   temp / humidity / pressure   (sensor API)
 *   - TSL2591  ambient light / IR           (sensor API)
 *   - PMSA003I PM1.0 / 2.5 / 10, >0.3 um count (sensor API, out-of-tree)
 *   - SGP30    TVOC (and eCO2, logged only) (sensor API, out-of-tree)
 *   - SCD-43   true CO2                     (sensor API, Zephyr's scd4x)
 *   - MAX17048 battery voltage / charge     (fuel-gauge API)
 *   - INA219   battery current              (sensor API)
 * and shows them on the TFT (ui.c), switching its backlight off when the room
 * is dark (backlight.c). The red LED is kept off. The Boot
 * button pages through full-screen charts, and wakes the screen in a dark
 * room. A missing device is logged and skipped, never fatal. The BME280
 * temp/RH is fed to the SGP30 as absolute humidity for its on-chip
 * compensation, and its IAQ baseline is saved to flash (baseline.c); the
 * BME280 pressure is fed to the SCD-43 likewise. Wi-Fi
 * connects to the network stored on the device (wifi.c), and the clock is
 * set from SNTP once it does (timesync.c). Hourly averages go to
 * a long-term log in flash (ltlog.c), and a LAN web dashboard serves it all
 * (web.c, web/index.html).
 */

#include <math.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/fuel_gauge.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>

#include <zephyr/drivers/sensor/scd4x.h>

#include <sensor_box/sgp30.h>

#include "backlight.h"
#include "baseline.h"
#include "history.h"
#include "light.h"
#include "ltlog.h"
#include "readings.h"
#include "sdcard.h"
#include "sdlog.h"
#include "timesync.h"
#include "ui.h"
#include "web.h"
#include "wifi.h"

LOG_MODULE_REGISTER(sensor_box, LOG_LEVEL_INF);

/* How many 1 Hz ticks between full readings / report lines. */
#define REPORT_EVERY_TICKS 5U

/* led0 -> &red_led (gpio0 15, active high): held off; no heartbeat blink. */
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

/* I2C devices from app.overlay; *_OR_NULL keeps the build fine if removed. */
static const struct device *const bme280 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(bme280));
static const struct device *const max17048 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(max17048));
static const struct device *const ina219 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(ina219));
static const struct device *const pmsa003i = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pmsa003i));
static const struct device *const sgp30 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(sgp30));
static const struct device *const scd4x = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(scd4x));

/*
 * Absolute humidity in g/m^3 from temperature (degC) and relative humidity (%),
 * via the Magnus approximation of saturation vapour pressure.
 */
static double abs_humidity_g_m3(double t_c, double rh_pct)
{
	double sat_hpa = 6.112 * exp((17.62 * t_c) / (243.12 + t_c));
	double vp_hpa = (rh_pct / 100.0) * sat_hpa;

	return 216.7 * vp_hpa / (273.15 + t_c);
}

/*
 * Station pressure -> sea-level pressure (hPa), for an altitude in metres and
 * the current temperature in degC. Hypsometric formula with the standard
 * lapse rate, as used for weather-report (QNH-style) pressure.
 */
static double sea_level_hpa(double station_hpa, double alt_m, double t_c)
{
	double lapse = 0.0065 * alt_m;

	return station_hpa * pow(1.0 - lapse / (t_c + lapse + 273.15), -5.257);
}

/* Push absolute humidity (g/m^3) to the SGP30 for on-chip compensation. */
static void feed_sgp30_humidity(double ah_g_m3)
{
	if (sgp30 == NULL || !device_is_ready(sgp30)) {
		return;
	}

	struct sensor_value ah;

	sensor_value_from_double(&ah, ah_g_m3);
	sensor_attr_set(sgp30, SENSOR_CHAN_ALL,
			(enum sensor_attribute)SENSOR_ATTR_SGP30_ABS_HUMIDITY, &ah);
}

/*
 * Push station pressure to the SCD-4x: its CO2 reading depends on air
 * density (about 1.4 % per 10 hPa). Only sent when the whole-hPa value
 * changes.
 */
static int32_t scd4x_pressure_sent;	/* 0 = send again (e.g. after a restart) */

static void feed_scd4x_pressure(double press_hpa)
{
	if (scd4x == NULL || !device_is_ready(scd4x)) {
		return;
	}

	int32_t hpa = (int32_t)lround(press_hpa);

	if (hpa == scd4x_pressure_sent || hpa < 700 || hpa > 1200) {
		return;
	}

	struct sensor_value v = { .val1 = hpa };

	if (sensor_attr_set(scd4x, SENSOR_CHAN_ALL,
			    (enum sensor_attribute)SENSOR_ATTR_SCD4X_AMBIENT_PRESSURE, &v) == 0) {
		scd4x_pressure_sent = hpa;
	}
}

/*
 * Turn the SCD-4x's automatic self-calibration (ASC) off. ASC assumes the
 * lowest reading of each period (~weekly) is fresh outdoor air at ~400 ppm,
 * which a closed room may never see, so it would drag readings down; the
 * factory calibration checked out outdoors. The setting is not persisted
 * (no EEPROM write each boot), so it's sent again at every boot.
 */
static void scd4x_disable_asc(void)
{
	if (scd4x == NULL || !device_is_ready(scd4x)) {
		return;
	}

	struct sensor_value off = { .val1 = 0 };

	if (sensor_attr_set(scd4x, SENSOR_CHAN_ALL,
			    (enum sensor_attribute)SENSOR_ATTR_SCD4X_AUTOMATIC_CALIB_ENABLE,
			    &off) == 0) {
		LOG_INF("scd4x: automatic self-calibration off");
	} else {
		LOG_WRN("scd4x: failed to turn automatic self-calibration off");
	}
}

/*
 * The SCD-4x can fall silent without any error: after a supply dip it sits
 * idle (reads 0 ppm), or it delivers one sample and then no more, and the
 * driver quietly keeps returning the last value. Real readings jitter by a
 * few ppm every 5 s, so the same value for SCD4X_STALE_REPORTS reports in a
 * row (~2 min) means it has stopped measuring. Setting an attribute makes the
 * driver stop and restart periodic measurement, and ASC and the ambient
 * pressure are lost with the sensor's state, so redo both.
 */
#define SCD4X_STALE_REPORTS 24U

static void scd4x_restart(void)
{
	scd4x_pressure_sent = 0;
	scd4x_disable_asc();
}

static void report_bme280(struct readings *r)
{
	if (bme280 == NULL || !device_is_ready(bme280)) {
		LOG_WRN("bme280: not ready, skipping");
		return;
	}

	if (sensor_sample_fetch(bme280) != 0) {
		LOG_WRN("bme280: sample fetch failed");
		return;
	}

	struct sensor_value temp, press, humidity;

	sensor_channel_get(bme280, SENSOR_CHAN_AMBIENT_TEMP, &temp);
	sensor_channel_get(bme280, SENSOR_CHAN_PRESS, &press);
	sensor_channel_get(bme280, SENSOR_CHAN_HUMIDITY, &humidity);

	/* Zephyr reports temp in degC, pressure in kPa, humidity in %RH. */
	double temp_c = sensor_value_to_double(&temp);
	double rh_pct = sensor_value_to_double(&humidity);

	double press_hpa = sensor_value_to_double(&press) * 10.0;
	double press_sl_hpa = sea_level_hpa(press_hpa, CONFIG_SENSOR_BOX_ALTITUDE_M, temp_c);
	double ah_g_m3 = abs_humidity_g_m3(temp_c, rh_pct);

	LOG_INF("bme280:  %.2f C  %.2f %%RH  %.2f hPa (%.2f hPa MSL)  (AH %.2f g/m3)",
		temp_c, rh_pct, press_hpa, press_sl_hpa, ah_g_m3);

	r->climate_ok = true;
	r->temp_c = temp_c;
	r->rh_pct = rh_pct;
	r->ah_g_m3 = ah_g_m3;
	r->press_hpa = press_hpa;
	r->press_sl_hpa = press_sl_hpa;

	feed_sgp30_humidity(ah_g_m3);
	feed_scd4x_pressure(press_hpa);
}

/*
 * The light sensor is read every tick (second), not just every report, so
 * the backlight follows the room quickly. Auto-gain and the lux formula live
 * in light.c.
 */
static bool light_ok;
static double light_lux;

static void poll_light(void)
{
	light_ok = light_read(&light_lux);
	backlight_set_ambient(light_ok, light_lux);
}

static void report_tsl2591(struct readings *r)
{
	if (!light_ok) {
		LOG_INF("tsl2591: no reading (settling or unavailable)");
		return;
	}

	LOG_INF("tsl2591: %.4g lux (%.1f dB, gain %s)", light_lux, light_db(light_lux),
		light_gain_name());
	r->light_ok = true;
	r->lux = light_lux;
}

static void report_max17048(struct readings *r)
{
	if (max17048 == NULL || !device_is_ready(max17048)) {
		LOG_WRN("max17048: not ready, skipping");
		return;
	}

	union fuel_gauge_prop_val v_uv, soc_pct;

	if (fuel_gauge_get_prop(max17048, FUEL_GAUGE_VOLTAGE, &v_uv) != 0 ||
	    fuel_gauge_get_prop(max17048, FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE,
				&soc_pct) != 0) {
		LOG_WRN("max17048: read failed");
		return;
	}

	/* voltage is microvolts; relative_state_of_charge is whole percent. */
	LOG_INF("battery: %.3f V  %u%%",
		(double)v_uv.voltage / 1e6, soc_pct.relative_state_of_charge);

	r->batt_ok = true;
	r->batt_v = (double)v_uv.voltage / 1e6;
	r->batt_pct = soc_pct.relative_state_of_charge;
}

static void report_ina219(struct readings *r)
{
	if (ina219 == NULL || !device_is_ready(ina219)) {
		return;		/* optional: not every box has one */
	}

	/* Blocks for one triggered, averaged conversion (~70 ms). */
	if (sensor_sample_fetch_chan(ina219, SENSOR_CHAN_CURRENT) != 0) {
		LOG_WRN("ina219: sample fetch failed");
		return;
	}

	struct sensor_value amps;

	sensor_channel_get(ina219, SENSOR_CHAN_CURRENT, &amps);
	r->batt_i_ok = true;
	r->batt_ma = sensor_value_to_double(&amps) * 1000.0;
	LOG_INF("ina219:  %+.1f mA (%s)", r->batt_ma,
		r->batt_ma > 0.0 ? "charging" : "from battery");
}

static void report_pmsa003i(struct readings *r)
{
	if (pmsa003i == NULL || !device_is_ready(pmsa003i)) {
		LOG_WRN("pmsa003i: not ready, skipping");
		return;
	}

	int ret = sensor_sample_fetch(pmsa003i);

	if (ret == -EAGAIN) {
		LOG_INF("pmsa003i: warming up");
		r->pm_warming = true;
		return;
	}
	if (ret != 0) {
		LOG_WRN("pmsa003i: sample fetch failed: %d", ret);
		return;
	}

	struct sensor_value pm1, pm25, pm10, pc03;

	sensor_channel_get(pmsa003i, SENSOR_CHAN_PM_1_0, &pm1);
	sensor_channel_get(pmsa003i, SENSOR_CHAN_PM_2_5, &pm25);
	sensor_channel_get(pmsa003i, SENSOR_CHAN_PM_10, &pm10);
	/* Counted per 0.1 L. */
	sensor_channel_get(pmsa003i, SENSOR_CHAN_PM_0_3_COUNT, &pc03);

	LOG_INF("pmsa003i: PM1.0 %d  PM2.5 %d  PM10 %d  ug/m3  >0.3um %d /L",
		pm1.val1, pm25.val1, pm10.val1, pc03.val1 * 10);

	r->pm_ok = true;
	r->pm1_0 = pm1.val1;
	r->pm2_5 = pm25.val1;
	r->pm10 = pm10.val1;
	r->pc03_per_l = pc03.val1 * 10;
}

static void report_sgp30(struct readings *r)
{
	if (sgp30 == NULL || !device_is_ready(sgp30)) {
		LOG_WRN("sgp30: not ready, skipping");
		return;
	}

	int ret = sensor_sample_fetch(sgp30);

	if (ret == -EAGAIN) {
		LOG_INF("sgp30: warming up");
		r->gas_warming = true;
		return;
	}
	if (ret != 0) {
		LOG_WRN("sgp30: sample fetch failed: %d", ret);
		return;
	}

	struct sensor_value eco2, tvoc;

	sensor_channel_get(sgp30, SENSOR_CHAN_CO2, &eco2);
	sensor_channel_get(sgp30, SENSOR_CHAN_VOC, &tvoc);

	LOG_INF("sgp30:   eCO2 %d ppm  TVOC %d ppb", eco2.val1, tvoc.val1);

	r->gas_ok = true;
	r->tvoc_ppb = tvoc.val1;
}

static void report_scd4x(struct readings *r)
{
	if (scd4x == NULL || !device_is_ready(scd4x)) {
		return;		/* not fitted: quietly, as it may well not be */
	}
	r->co2_present = true;

	/* Reads the newest measurement; without a new one it keeps the last. */
	if (sensor_sample_fetch(scd4x) != 0) {
		LOG_WRN("scd4x: sample fetch failed");
		return;
	}

	struct sensor_value co2;

	sensor_channel_get(scd4x, SENSOR_CHAN_CO2, &co2);

	static int32_t last_ppm = -1;
	static uint32_t same_count;

	if (co2.val1 == last_ppm) {
		same_count++;
	} else {
		last_ppm = co2.val1;
		same_count = 0;
	}
	if (same_count >= SCD4X_STALE_REPORTS) {
		LOG_WRN("scd4x: stuck at %d ppm for %u reports, restarting it",
			co2.val1, same_count);
		same_count = 0;
		scd4x_restart();
		r->co2_warming = true;	/* don't show or log the stale value */
		return;
	}

	if (co2.val1 == 0) {
		/* Nothing measured yet (the first takes 5 s). */
		LOG_INF("scd4x: warming up");
		r->co2_warming = true;
		return;
	}

	LOG_INF("scd4x:   CO2 %d ppm", co2.val1);
	r->co2_ok = true;
	r->co2_ppm = co2.val1;
}

/* Boot button (sw0, IO9): wakes the screen when it's dark. Runs on the input thread. */
static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_KEY || evt->code != INPUT_KEY_0) {
		return;
	}
	LOG_INF("button: %s", evt->value ? "pressed" : "released");
	if (evt->value != 1) {
		return;
	}
	backlight_wake();
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_PARENT(DT_ALIAS(sw0))), on_input, NULL);

int main(void)
{
	LOG_INF("sensor-box starting on %s", CONFIG_BOARD_TARGET);

	if (!gpio_is_ready_dt(&led) ||
	    gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE) != 0) {
		LOG_ERR("LED GPIO not available");
	}

	/* A missing display is logged and skipped, like any other device. */
	bool have_ui = ui_init() == 0;

	scd4x_disable_asc();
	backlight_init();
	baseline_init();
	light_init();
	ltlog_init();
	sdcard_init();
	sdlog_init();
	timesync_init();
	wifi_init();
	web_init();

	uint32_t tick = 0;

	while (1) {
		poll_light();

		if (tick % REPORT_EVERY_TICKS == 0) {
			struct readings r = { 0 };

			LOG_INF("--- tick %u ---", tick);
			report_bme280(&r);
			report_tsl2591(&r);
			report_pmsa003i(&r);
			report_sgp30(&r);
			report_scd4x(&r);
			report_max17048(&r);
			report_ina219(&r);
			r.wifi_ok = wifi_is_connected();

			history_add(&r);
			ltlog_add(&r);
			sdlog_add(&r);
			web_update(&r);
			baseline_tick();

			if (have_ui) {
				ui_update(&r);
			}
		}

		tick++;
		k_sleep(K_SECONDS(1));
	}

	return 0;
}
