#ifndef COURSE_SENSOR_H
#define COURSE_SENSOR_H

#include <stdint.h>
#include "ov7670.h"

/* Run once AFTER ov2640_init(), before starting USB capture. Disables the
 * sensor's AEC, AGC, AWB and gamma; fixes analogue gain and sets exposure.
 * Returns 0 only if every SCCB transaction succeeds. Values and performance
 * require verification on the actual sensor and optical setup. */
int course_sensor_init(struct ov2640_config *config, uint16_t exposure);

/* Write the 16-bit AEC code, preserving unrelated register fields. Call only
 * after successful init and between captures. It is a sensor timing code,
 * not a value in microseconds. A failed multi-register write may partially
 * update exposure: stop the controller and reinitialize on any error. */
int course_sensor_set_exposure(struct ov2640_config *config, uint16_t exposure);

#endif
