/*
 * Copyright (c) 2023 joshua stein <jcs@jcs.org>
 * Copyright (c) 2026 Eric Helgeson <eric@bluescsi.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
#ifdef BLUESCSI_NETWORK
#include "BlueSCSI_platform.h"
#include "BlueSCSI_platform_network.h"
#include "BlueSCSI_log.h"
#include "BlueSCSI_config.h"
#include "BlueSCSI_settings.h"
#include <scsi.h>
#include <network.h>

extern "C" {

#include <cyw43.h>
#include <pico/cyw43_arch.h>
#include <pico/cyw43_driver.h>
#include <pico/unique_id.h>
#include <hardware/clocks.h>

#ifndef CYW43_IOCTL_GET_RSSI
#define CYW43_IOCTL_GET_RSSI (0xfe)
#endif

#define PICO_W_GPIO_LED_PIN 0
#define PICO_W_LED_ON() cyw43_arch_gpio_put(PICO_W_GPIO_LED_PIN, 1)
#define PICO_W_LED_OFF() cyw43_arch_gpio_put(PICO_W_GPIO_LED_PIN, 0)
#define PICO_W_LONG_BLINK_DELAY 200
#define PICO_W_SHORT_BLINK_DELAY 75

// Keep the CYW43 SPI clock around or below 50 MHz (PIO clock = 2 * SPI).
// Uses an integer divider so defaults (<= 204 MHz) keep the SDK div=2
// untouched while TurboMax (250-251 MHz) drops to div=3 (~42 MHz SPI).
#define CYW43_PIO_MAX_HZ 102000000u

static void platform_network_set_bus_clkdiv()
{
#if CYW43_PIO_CLOCK_DIV_DYNAMIC
	uint32_t div = (clock_get_hz(clk_sys) + CYW43_PIO_MAX_HZ - 1u) / CYW43_PIO_MAX_HZ;
	if (div < 2u)
		div = 2u;
	cyw43_set_pio_clkdiv_int_frac8(div, 0);
#endif
}

// A default DaynaPort-compatible MAC
static const char defaultMAC[] = { 0x00, 0x80, 0x19, 0xc0, 0xff, 0xee };

static bool network_in_use = false;

// Whether the WiFi interface answered the boot-time check in
// platform_network_iface_check(). The RM2 module is optional on Ultra,
// so this stays false until the module is actually detected.
static bool network_iface_present = false;

// WiFi reconnection state (file-static so wifi_join can reset on credential change)
static uint32_t wifi_reconnect_time = 0;
static uint32_t wifi_reconnect_interval = WIFI_RECONNECT_INTERVAL;
static int wifi_reconnect_attempts = 0;

// How long to wait for an association to finish before reporting it stalled.
#define WIFI_JOIN_STALL_TIMEOUT 30000

// Start of the most recent join attempt, or 0 once the link is up.
static uint32_t wifi_join_time = 0;
static bool wifi_join_stall_reported = false;

static const char *wifi_security_name(uint8_t security)
{
	switch (security)
	{
		case WIFI_SECURITY_WPA2_AES:  return "WPA2 AES PSK";
		case WIFI_SECURITY_WPA3:      return "WPA3 SAE";
		case WIFI_SECURITY_WPA3_WPA2: return "WPA3/WPA2 SAE";
		default:                      return "WPA/WPA2 PSK";
	}
}

static uint32_t wifi_security_auth(uint8_t security)
{
	switch (security)
	{
		case WIFI_SECURITY_WPA2_AES:  return CYW43_AUTH_WPA2_AES_PSK;
		case WIFI_SECURITY_WPA3:      return CYW43_AUTH_WPA3_SAE_AES_PSK;
		case WIFI_SECURITY_WPA3_WPA2: return CYW43_AUTH_WPA3_WPA2_AES_PSK;
		default:                      return CYW43_AUTH_WPA2_MIXED_PSK;
	}
}

// Whether the current association was made with a passphrase. The CYW43 driver
// has no getter for the auth mode of a live association, so remember what was
// asked for at join time.
static bool wifi_join_secured = false;

bool platform_network_supported()
{
	/* from cores/rp2040/RP2040Support.h */
#if defined(BLUESCSI_ULTRA)
	return network_iface_present;
#elif !defined(PICO_CYW43_SUPPORTED) || defined(BLUESCSI_ULTRA_WIDE)
	return false;
#else
	extern bool __isPicoW;
	return __isPicoW;
#endif
}

int platform_network_init(char *mac)
{
	pico_unique_board_id_t board_id;
	uint8_t set_mac[6], read_mac[6];

	if (!platform_network_supported()) {
		return -1;
	}

	logmsg(" ");
	logmsg("=== Network Initialization ===");

	memset(wifi_network_list, 0, sizeof(wifi_network_list));

	// Recompute divider after speed-grade reclock
	platform_network_set_bus_clkdiv();

	cyw43_deinit(&cyw43_state);
	cyw43_init(&cyw43_state);

	if (mac == NULL || (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 && mac[3] == 0 && mac[4] == 0 && mac[5] == 0))
	{
		mac = (char *)&set_mac;
		// char octal_strings[8][4] = {0};
		memcpy(mac, defaultMAC, sizeof(set_mac));

		// retain Dayna vendor but use a device id specific to this board
		pico_get_unique_board_id(&board_id);

		dbgmsg("Unique board id: ", board_id.id[0], " ", board_id.id[1], " ", board_id.id[2], " ", board_id.id[3], " ",
									board_id.id[4], " ", board_id.id[5], " ", board_id.id[6], " ", board_id.id[7]);

		if (board_id.id[3] != 0 && board_id.id[4] != 0 && board_id.id[5] != 0)
		{
			mac[3] = board_id.id[3];
			mac[4] = board_id.id[4];
			mac[5] = board_id.id[5];
		}

		memcpy(scsiDev.boardCfg.wifiMACAddress, mac, sizeof(scsiDev.boardCfg.wifiMACAddress));
	}

	// setting the MAC requires libpico to be compiled with CYW43_USE_OTP_MAC=0
	memcpy(cyw43_state.mac, mac, sizeof(cyw43_state.mac));
	cyw43_arch_enable_sta_mode();

	// cyw43_arch_enable_sta_mode() ignores errors from cyw43_wifi_on()
	if (cyw43_state.itf_state == 0)
		logmsg("ERROR: Wi-Fi interface did not come up (CYW43/RM2 did not respond). "
		       "Scans and joins will fail. Check the SpeedGrade setting in ", CONFIGFILE);
	else
	{
		// long signal blink at network initialization
		PICO_W_LED_OFF();
		PICO_W_LED_ON();
		platform_delay_ms(PICO_W_LONG_BLINK_DELAY);
		PICO_W_LED_OFF();
	}

	cyw43_wifi_get_mac(&cyw43_state, CYW43_ITF_STA, read_mac);
	char mac_hex_string[4*6] = {0};
	sprintf(mac_hex_string, "%02X:%02X:%02X:%02X:%02X:%02X", read_mac[0], read_mac[1], read_mac[2], read_mac[3], read_mac[4], read_mac[5]);
	logmsg("Wi-Fi MAC: ", mac_hex_string);
	if (memcmp(mac, read_mac, sizeof(read_mac)) != 0)
		logmsg("WARNING: Wi-Fi MAC is not what was requested (", mac_hex_string,"), is libpico not compiled with CYW43_USE_OTP_MAC=0?");

	network_in_use = true;

	platform_smps_pwm_restore();
	return 0;
}

void platform_network_add_multicast_address(uint8_t *mac)
{
	int ret;

	if ((ret = cyw43_wifi_update_multicast_filter(&cyw43_state, mac, true)) != 0)
		logmsg( __func__, ": cyw43_wifi_update_multicast_filter: ", ret);
}

bool platform_network_wifi_join(char *ssid, char *password, bool reconnect)
{
	int ret;

	if (!platform_network_supported())
		return false;

	// Explicit join (e.g. SCSI command with new credentials) resets reconnect state
	if (!reconnect)
	{
		wifi_reconnect_attempts = 0;
		wifi_reconnect_interval = WIFI_RECONNECT_INTERVAL;
		wifi_reconnect_time = platform_millis();
	}

	wifi_join_secured = (password != NULL && password[0] != 0);

	if (password == NULL || password[0] == 0)
	{
		if (!reconnect)
			logmsg("Connecting to Wi-Fi SSID \"", ssid, "\" with no authentication");
		ret = cyw43_arch_wifi_connect_async(ssid, NULL, CYW43_AUTH_OPEN);
	}
	else
	{
		uint8_t security = scsiDev.boardCfg.wifiSecurity;

		if (!reconnect)
			logmsg("Connecting to Wi-Fi SSID \"", ssid, "\" with ", wifi_security_name(security));
		ret = cyw43_arch_wifi_connect_async(ssid, password, wifi_security_auth(security));
	}

	if (ret == 0)
	{
		wifi_join_time = platform_millis();
		wifi_join_stall_reported = false;

		if (!reconnect)
		{
			// Short single blink at start of connection sequence
			PICO_W_LED_OFF();
			platform_delay_ms(PICO_W_SHORT_BLINK_DELAY);
			PICO_W_LED_ON();
			platform_delay_ms(PICO_W_SHORT_BLINK_DELAY);
			PICO_W_LED_OFF();
		}
	}
	else
	{
		logmsg("Error occurred starting the Wi-Fi interface to SSID ", ssid);
	}
	return (ret == 0);
}

void platform_network_poll()
{
	static int last_network_status = CYW43_LINK_DOWN;
	if (!network_in_use)
		return;
	int status = cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA);
	char * ssid = scsiDev.boardCfg.wifiSSID;
	if ((last_network_status != status) && (status == CYW43_LINK_BADAUTH || status == CYW43_LINK_NONET || status == CYW43_LINK_FAIL || status == CYW43_LINK_NOIP))
	{
		switch (status)
		{
			case CYW43_LINK_NOIP:
				logmsg("Wi-Fi connected to ", ssid, " but was not assigned an IP");
				break;
			case CYW43_LINK_BADAUTH:
				logmsg("Wi-Fi authentication failure connecting to \"", ssid, "\", please check the settings \"WiFiPassword\" and \"WiFiSecurity\" (currently ",
					wifi_security_name(scsiDev.boardCfg.wifiSecurity), ") in ", CONFIGFILE);
				break;
			case CYW43_LINK_NONET:
				logmsg("Wi-Fi SSID ", ssid, " not found, possible out of range or down");
				break;
			case CYW43_LINK_FAIL:
				logmsg("Wi-Fi connection to ", ssid, " failed");
				break;
		}
		wifi_reconnect_time = platform_millis();
	}

	// An association that never completes sits at CYW43_LINK_JOIN forever
	if (!wifi_join_stall_reported
		&& wifi_join_time != 0
		&& status == CYW43_LINK_JOIN
		&& (uint32_t)(platform_millis() - wifi_join_time) > WIFI_JOIN_STALL_TIMEOUT)
	{
		wifi_join_stall_reported = true;
		logmsg("Wi-Fi association to \"", ssid, "\" has not completed after 30 seconds, if it does not connect check that \"WiFiSecurity\" (currently ",
			wifi_security_name(scsiDev.boardCfg.wifiSecurity), ") in ", CONFIGFILE, " matches the access point");
	}

	// Reset reconnect state when link comes back up
	if (status == CYW43_LINK_JOIN || status == CYW43_LINK_NOIP)
	{
		wifi_reconnect_attempts = 0;
		wifi_reconnect_interval = WIFI_RECONNECT_INTERVAL;
	}

	if (status <= CYW43_LINK_DOWN
		&& status != CYW43_LINK_BADAUTH
		&& ssid[0] != '\0'
		&& scsiDev.phase == BUS_FREE
		&& wifi_reconnect_attempts < WIFI_RECONNECT_MAX_ATTEMPTS
		&& (uint32_t)(platform_millis() - wifi_reconnect_time) > wifi_reconnect_interval)
	{
		wifi_reconnect_time = platform_millis();
		wifi_reconnect_attempts++;
		logmsg("Attempting Wi-Fi reconnection to \"", ssid, "\" (attempt ", wifi_reconnect_attempts, "/", WIFI_RECONNECT_MAX_ATTEMPTS, ")");
		platform_network_wifi_join(ssid, scsiDev.boardCfg.wifiPassword, true);
		wifi_reconnect_interval *= 2;

		if (wifi_reconnect_attempts >= WIFI_RECONNECT_MAX_ATTEMPTS)
			logmsg("Wi-Fi reconnection limit reached, no further attempts will be made");
	}

	last_network_status = status;
	cyw43_arch_poll();
}

int platform_network_send(uint8_t *buf, size_t len)
{
	int ret = cyw43_send_ethernet(&cyw43_state, 0, len, buf, 0);
	if (ret != 0)
		logmsg("cyw43_send_ethernet failed: ", ret);

	return ret;
}

bool platform_network_iface_check()
{
	platform_network_set_bus_clkdiv();
	cyw43_deinit(&cyw43_state);
	cyw43_init(&cyw43_state);
	network_iface_present = (0 == cyw43_gpio_set(&cyw43_state, PICO_W_GPIO_LED_PIN, 1));
	return network_iface_present;
}

void platform_network_deinit()
{
	platform_network_set_bus_clkdiv();
	cyw43_init(&cyw43_state);
	cyw43_gpio_set(&cyw43_state, PICO_W_GPIO_LED_PIN, 0);
	// CD audio holds the regulator in PWM mode through WL_GPIO1: keep the chip up
	if (platform_smps_pwm_restore())
		return;
	cyw43_deinit(&cyw43_state);
}

static int platform_network_wifi_scan_result(void *env, const cyw43_ev_scan_result_t *result)
{
	struct wifi_network_entry *entry = NULL;

	if (!result || !result->ssid_len || !result->ssid[0])
		return 0;

	for (int i = 0; i < WIFI_NETWORK_LIST_ENTRY_COUNT; i++)
	{
		// take first available
		if (wifi_network_list[i].ssid[0] == '\0')
		{
			entry = &wifi_network_list[i];
			break;
		}
		// or if we've seen this network before, use this slot
		else if (strcmp((char *)result->ssid, wifi_network_list[i].ssid) == 0)
		{
			entry = &wifi_network_list[i];
			break;
		}
	}

	if (!entry)
	{
		// no available slots, insert according to our RSSI
		for (int i = 0; i < WIFI_NETWORK_LIST_ENTRY_COUNT; i++)
		{
			if (result->rssi > wifi_network_list[i].rssi)
			{
				// shift everything else down
				for (int j = WIFI_NETWORK_LIST_ENTRY_COUNT - 1; j > i; j--)
					wifi_network_list[j] = wifi_network_list[j - 1];

				entry = &wifi_network_list[i];
				memset(entry, 0, sizeof(struct wifi_network_entry));
				break;
			}
		}
	}

	if (entry == NULL)
		return 0;

	if (entry->rssi == 0 || result->rssi > entry->rssi)
	{
		entry->channel = result->channel;
		entry->rssi = result->rssi;
	}
	if (result->auth_mode & 7)
		entry->flags = WIFI_NETWORK_FLAG_AUTH;
	strncpy(entry->ssid, (const char *)result->ssid, sizeof(entry->ssid));
	entry->ssid[sizeof(entry->ssid) - 1] = '\0';
	memcpy(entry->bssid, result->bssid, sizeof(entry->bssid));

	return 0;
}

int platform_network_wifi_start_scan()
{
	if (cyw43_wifi_scan_active(&cyw43_state))
		return -1;

	cyw43_wifi_scan_options_t scan_options = { 0 };
	memset(wifi_network_list, 0, sizeof(wifi_network_list));
	int ret = cyw43_wifi_scan(&cyw43_state, &scan_options, NULL, platform_network_wifi_scan_result);
	if (ret != 0)
		logmsg("Failed to start Wi-Fi scan: ", ret,
		       cyw43_state.itf_state == 0 ? " (Wi-Fi interface is down)" : "");
	return ret;
}

int platform_network_wifi_scan_finished()
{
	return !cyw43_wifi_scan_active(&cyw43_state);
}

void platform_network_wifi_dump_scan_list()
{
	struct wifi_network_entry *entry = NULL;
	
	for (int i = 0; i < WIFI_NETWORK_LIST_ENTRY_COUNT; i++)
	{
		entry = &wifi_network_list[i];

		if (entry->ssid[0] == '\0')
			break;
			
		logmsg("wifi[",i,"] = ",entry->ssid,", channel ",(int)entry->channel,", rssi ",(int)entry->rssi,
				", bssid ",(uint8_t) entry->bssid[0],":",(uint8_t) entry->bssid[1],":",(uint8_t) entry->bssid[2],":",
				(uint8_t) entry->bssid[3],":",(uint8_t) entry->bssid[4],":",(uint8_t) entry->bssid[5],", flags ", entry->flags);
	}
}

int platform_network_wifi_rssi()
{
	int32_t rssi = 0;

    cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_RSSI, sizeof(rssi), (uint8_t *)&rssi, CYW43_ITF_STA);
	return rssi;
}

char * platform_network_wifi_ssid()
{
	struct ssid_t {
		uint32_t ssid_len;
		uint8_t ssid[32 + 1];
	} ssid;
	static char cur_ssid[32 + 1];

	memset(cur_ssid, 0, sizeof(cur_ssid));

	int ret = cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_SSID, sizeof(ssid), (uint8_t *)&ssid, CYW43_ITF_STA);
	if (ret)
	{
		logmsg("Failed getting Wi-Fi SSID: ", ret);
		return NULL;
	}

	ssid.ssid[sizeof(ssid.ssid) - 1] = '\0';
	if (ssid.ssid_len < sizeof(ssid.ssid))
		ssid.ssid[ssid.ssid_len] = '\0';
	
	strlcpy(cur_ssid, (char *)ssid.ssid, sizeof(cur_ssid));
	return cur_ssid;
}

char * platform_network_wifi_bssid()
{
	static char bssid[6];

	memset(bssid, 0, sizeof(bssid));

	int ret = cyw43_wifi_get_bssid(&cyw43_state, (uint8_t *)bssid);
	if (ret)
	{
		dbgmsg("Failed getting Wi-Fi BSSID: ", ret);
		return NULL;
	}

	return bssid;
}

uint8_t platform_network_wifi_flags()
{
	if (!wifi_join_secured)
		return 0;

	// Only claim authentication for an association that actually happened
	if (cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA) < CYW43_LINK_JOIN)
		return 0;

	return WIFI_NETWORK_FLAG_AUTH;
}

int platform_network_wifi_channel()
{
	int32_t channel = 0;

    cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_CHANNEL, sizeof(channel), (uint8_t *)&channel, CYW43_ITF_STA);
	return channel;
}

// Provide cyw43_tcpip_link_status (not available without lwIP).
// Required by cyw43_arch_wifi_connect_timeout_ms.
int cyw43_tcpip_link_status(cyw43_t *self, int itf)
{
	return cyw43_wifi_link_status(self, itf);
}

// these override weakly-defined functions in pico-sdk

void cyw43_cb_process_ethernet(void *cb_data, int itf, size_t len, const uint8_t *buf)
{
	scsiNetworkEnqueue(buf, len);
}

void cyw43_cb_tcpip_set_link_down(cyw43_t *self, int itf)
{
	logmsg("Disassociated from Wi-Fi SSID \"",  (char *)self->ap_ssid,"\"");
}

void cyw43_cb_tcpip_set_link_up(cyw43_t *self, int itf)
{
	char *ssid = platform_network_wifi_ssid();

	// The link is genuinely up, so stop watching for a stalled association.
	wifi_join_time = 0;
	wifi_join_stall_reported = false;

	if (ssid)
	{
		logmsg("Successfully connected to Wi-Fi SSID \"",ssid,"\"");
		// blink LED 3 times when connected
		PICO_W_LED_OFF();
		for (uint8_t i = 0; i < 3; i++)
		{
			platform_delay_ms(PICO_W_SHORT_BLINK_DELAY);
			PICO_W_LED_ON();
			platform_delay_ms(PICO_W_SHORT_BLINK_DELAY);
			PICO_W_LED_OFF();
		}
	}
}

}
#else
bool platform_network_supported() { return false; }
#endif // BLUESCSI_NETWORK
