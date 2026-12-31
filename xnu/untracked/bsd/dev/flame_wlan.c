/*
 * cmi QCA6390 shim for flame_wlan_* (connects cmi_wifi.c to flame_sta.c / redwood_net / wifid).
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct flame_wlan_bss {
	uint8_t bssid[6];
	uint8_t ssid[32], ssid_length;
	uint16_t frequency;
	int16_t rssi;
	uint16_t beacon_interval, capability;
	uint32_t age_ms;
	uint16_t elements_length;
	uint8_t elements[768];
};

extern void flame_sta_init(void);
extern void (*cmi_wlan_ready_hook)(void);
extern void (*cmi_wlan_rx_hook)(const uint8_t *frame, size_t length);
extern void (*cmi_wlan_link_hook)(bool up);
extern bool cmi_wlan_ready(void);
extern int  cmi_wlan_scan(void);
extern bool cmi_wlan_heard(unsigned index, struct flame_wlan_bss *bss);
extern void cmi_wlan_address(uint8_t address[6]);
extern int  cmi_wlan_join(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t *pass, unsigned pass_len);
extern int  cmi_wlan_join_pmk(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t pmk[32]);
extern int  cmi_wlan_leave(void);
extern bool cmi_wlan_joined(void);
extern bool cmi_wlan_transmit(const uint8_t *frame, size_t length);
extern bool cmi_wlan_link_bss(struct flame_wlan_bss *bss);
extern void cmi_wlan_start_auto(void);

void (*flame_wlan_ready_hook)(void);
void (*flame_wlan_rx_hook)(const uint8_t *frame, size_t length);
void (*flame_wlan_link_hook)(bool up);

static void bridge_ready(void) {
	if (flame_wlan_ready_hook) flame_wlan_ready_hook();
}

static void bridge_rx(const uint8_t *frame, size_t length) {
	if (flame_wlan_rx_hook) flame_wlan_rx_hook(frame, length);
}

static void bridge_link(bool up) {
	if (flame_wlan_link_hook) flame_wlan_link_hook(up);
}

bool flame_wlan_ready(void) { return cmi_wlan_ready(); }
int  flame_wlan_scan(void) { return cmi_wlan_scan(); }
bool flame_wlan_heard(unsigned index, struct flame_wlan_bss *bss) { return cmi_wlan_heard(index, bss); }
void flame_wlan_address(uint8_t address[6]) { cmi_wlan_address(address); }
int  flame_wlan_join(const uint8_t *s, unsigned sl, const uint8_t *b, const uint8_t *p, unsigned pl) { return cmi_wlan_join(s, sl, b, p, pl); }
int  flame_wlan_join_pmk(const uint8_t *s, unsigned sl, const uint8_t *b, const uint8_t pmk[32]) { return cmi_wlan_join_pmk(s, sl, b, pmk); }
int  flame_wlan_leave(void) { return cmi_wlan_leave(); }
bool flame_wlan_joined(void) { return cmi_wlan_joined(); }
bool flame_wlan_transmit(const uint8_t *f, size_t l) { return cmi_wlan_transmit(f, l); }
bool flame_wlan_link_bss(struct flame_wlan_bss *bss) { return cmi_wlan_link_bss(bss); }

void flame_wlan_init(void) {
	cmi_wlan_ready_hook = bridge_ready;
	cmi_wlan_rx_hook = bridge_rx;
	cmi_wlan_link_hook = bridge_link;
	flame_sta_init();
	cmi_wlan_start_auto();
}
