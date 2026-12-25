#include "firmware_isp.h"
#include "isp.h"

/* The patch configures a 160-pixel output width. Three RGB scratch rows. */
#define COURSE_MAX_WIDTH 160u
static uint8_t scratch[COURSE_MAX_WIDTH * 9u];
static isp_config cfg;
static int initialized;
static int calibration_status;
static int have_statistics;
static int awb_enabled;
static isp_statistics last_statistics;
static unsigned statistics_period;

void course_isp_reset(void)
{
    isp_config_default(&cfg);
    /* Keep the 3x3 filter available through isp_config, but leave it off by
     * default so the 160x120 path can meet the 10 fps USB target on RP2040. */
    cfg.filter_enabled = 0;
    /* Provisional curve; tune using real camera data. */
    (void)isp_set_gamma(&cfg, 1.2f);
    calibration_status = 0;
    have_statistics = 0;
    awb_enabled = 1;
    statistics_period = 0;
    initialized = 1;
}

static void ensure_initialized(void)
{
    if (!initialized) course_isp_reset();
}

int course_isp_get_config(isp_config *config)
{
    if (!config) return -1;
    ensure_initialized();
    *config = cfg;
    return 0;
}

int course_isp_set_config(const isp_config *config)
{
    if (!config || config->zoom_q8 < 256 || config->zoom_q8 > 2048) return -1;
    ensure_initialized();
    cfg = *config;
    return 0;
}

void course_isp_set_awb_enabled(int enabled)
{
    ensure_initialized();
    awb_enabled = enabled != 0;
}

void course_isp_request_black_calibration(void)
{
    ensure_initialized();
    calibration_status = 1;
}

int course_isp_black_calibration_status(void)
{
    ensure_initialized();
    return calibration_status;
}

int course_get_last_statistics(isp_statistics *out)
{
    if (!out || !have_statistics) return -1;
    *out = last_statistics;
    return 0;
}

int course_process_yuyv(const uint8_t *input, uint8_t *output,
                        unsigned width, unsigned height)
{
    unsigned y;
    isp_yuv_frame frame;
    int calibration_frame;
    if (!input || !output || width > COURSE_MAX_WIDTH) return -1;
    ensure_initialized();
    frame.data = input;
    frame.width = width;
    frame.height = height;
    frame.stride = (size_t)width * 2u;
    frame.order = ISP_YUYV;
    calibration_frame = calibration_status == 1;
    if (calibration_frame) {
        uint8_t black;
        if (isp_estimate_black_level(&frame, 64, &black) == 0) {
            cfg.black_level = black;
            calibration_status = 2;
        } else calibration_status = -1;
    }
    /* Statistics drive AWB and the slower AEC loop. Updating them every fourth
     * frame keeps those algorithms active while leaving enough CPU for video. */
    if (calibration_frame || ++statistics_period >= 4u) {
        statistics_period = 0;
        if (isp_collect_statistics(&frame, cfg.black_level, &last_statistics) != 0)
            return -1;
        /* Do not update white balance from a dark calibration frame or near-
         * black noise. Reuse the previous gains until the scene has light. */
        have_statistics = !calibration_frame;
        if (awb_enabled && !calibration_frame && last_statistics.y_sum / last_statistics.count >= 8 &&
            isp_gray_world_gains(&last_statistics, cfg.gain_q8) != 0) return -1;
    }
    for (y = 0; y < height; ++y) {
        if (isp_render_yuv_line(&frame, &cfg, y,
                output + (size_t)y * frame.stride, frame.stride,
                scratch, sizeof(scratch)) != 0) return -1;
    }
    return 0;
}
