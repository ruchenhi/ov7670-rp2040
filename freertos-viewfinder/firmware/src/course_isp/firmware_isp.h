#ifndef CAMERA_COURSE_FIRMWARE_ISP_H
#define CAMERA_COURSE_FIRMWARE_ISP_H

#include <stdint.h>
#include "isp.h"

/* These functions are single-threaded: call them from the capture task. */
void course_isp_reset(void);
int course_isp_get_config(isp_config *config);
int course_isp_set_config(const isp_config *config);
/* AWB is enabled by default. Disable it to use the configured RGB gains. */
void course_isp_set_awb_enabled(int enabled);
/* Cover the lens before requesting calibration. The next captured frame is
 * used once; return values: 1 pending, 2 succeeded, -1 rejected, 0 idle.
 * A rejected bright frame leaves the previous black level unchanged. */
void course_isp_request_black_calibration(void);
int course_isp_black_calibration_status(void);
/* Statistics from the latest frame before correction. Returns -1 until a
 * frame has been processed. A calibration frame should not drive AEC. */
int course_get_last_statistics(isp_statistics *out);

/* Both buffers contain width * height * 2 bytes and must not overlap.
 * The assumed input and output layout is YUYV, full range. The sensor output
 * must be checked on hardware before treating that assumption as established. */
int course_process_yuyv(const uint8_t *input, uint8_t *output,
                        unsigned width, unsigned height);

#endif
