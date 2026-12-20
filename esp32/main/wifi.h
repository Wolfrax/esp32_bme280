#ifndef WIFI_H
#define WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool ap_ok;            // rssi/channel/bssid valid
    int rssi;              // dBm
    int channel;
    char bssid[18];
    int disconnects;       // WIFI_EVENT_STA_DISCONNECTED events this wake (connect retries)
    int last_disc_reason;  // wifi_err_reason_t of the last disconnect, 0 = none
} wifi_diag_t;

void wifi_init_base(void);
void wifi_start_sta(void);
esp_err_t wifi_wait_connected(uint32_t timeout_ms);
void wifi_get_diag(wifi_diag_t *d);


#ifdef __cplusplus
}
#endif

#endif // WIFI_H