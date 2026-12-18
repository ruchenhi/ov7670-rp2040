#ifndef CAMERA_COURSE_ISP_H
#define CAMERA_COURSE_ISP_H

#include <stddef.h>
#include <stdint.h>

/* Both formats contain 2 bytes/pixel, share chroma per horizontal pair,
 * and describe full-range YUV. A real sensor's byte order/range needs testing. */
typedef enum { ISP_YUYV = 0, ISP_UYVY = 1 } isp_yuv_order;

typedef struct {
    const uint8_t *data;
    unsigned width, height;
    size_t stride;
    isp_yuv_order order;
} isp_yuv_frame;

typedef struct {
    uint64_t r_sum, g_sum, b_sum, y_sum;
    uint64_t count;
} isp_statistics;

typedef struct {
    uint8_t black_level;          /* RGB-domain offset, not sensor black calibration */
    uint16_t gain_q8[3];         /* RGB gains: 256 = 1.0 */
    int16_t matrix_q8[9];        /* row-major 3x3 matrix, 256 = 1.0 */
    uint8_t gamma_lut[256];
    unsigned zoom_q8;            /* 256 = 1x; 512 = 2x; nearest neighbour */
    int filter_enabled;          /* 3x3 box filter, replicate border */
} isp_config;

void isp_config_default(isp_config *cfg);
int isp_set_gamma(isp_config *cfg, float gamma);

uint8_t isp_black_subtract(uint8_t value, uint8_t black_level);

/* Full-frame statistics: the buffer is never modified. */
int isp_collect_statistics(const isp_yuv_frame *frame, uint8_t black_level,
                           isp_statistics *stats);
/* Estimate a common RGB-domain digital offset from a covered-lens frame.
 * Reject bright frames (channel average > max_mean). This is not a sensor
 * optical-black/ADC calibration; the sensor's own processing is upstream. */
int isp_estimate_black_level(const isp_yuv_frame *dark_frame, uint8_t max_mean,
                             uint8_t *black_level);
int isp_gray_world_gains(const isp_statistics *stats, uint16_t gains_q8[3]);
/* Recommends a bounded new exposure in arbitrary caller-supplied units;
 * it does not read/write sensor registers or close a hardware control loop. */
uint32_t isp_recommend_exposure(const isp_statistics *stats,
                                uint32_t current, uint32_t min_value,
                                uint32_t max_value, uint8_t target_luma);

/* Render one YUYV/UYVY output line, same width and height as source.
 * Source must remain intact and must not overlap output or scratch.
 * scratch_size >= width * 9 bytes, output_size >= width * 2 bytes.
 * A caller may send each output line to a separate destination; do not
 * overwrite the source frame while zoom/filter rendering is in progress. */
int isp_render_yuv_line(const isp_yuv_frame *frame, const isp_config *cfg,
                        unsigned output_y, uint8_t *output, size_t output_size,
                        uint8_t *scratch, size_t scratch_size);

#endif
