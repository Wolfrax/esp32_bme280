#ifndef MAX17048_H
#define MAX17048_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t max17048_init(void);
esp_err_t max17048_read(float *volts, float *soc_pct);
esp_err_t max17048_read_vcell(float *volts);
esp_err_t max17048_read_crate(float *pct_per_hour);   // gauge-measured rate, negative = discharging
esp_err_t max17048_set_hibernate(bool allow);

#ifdef __cplusplus
}
#endif

#endif // MAX17048_H
