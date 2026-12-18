/*
 * Portions based on TinyUSB's video example:
 * Copyright (c) 2019 Ha Thach (tinyusb.org)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "bsp/board.h"
#include "tusb.h"
#include "usb_descriptors.h"
#include "ov7670.h"
#include "firmware_isp.h"
#include "course_sensor.h"
#include "hardware/vreg.h"

enum {
  PIN_CAM_SIOC = 21,
  PIN_CAM_SIOD = 4,
  PIN_CAM_RESETB = 17,
  PIN_CAM_XCLK = 3,
  PIN_CAM_VSYNC = 16,
  PIN_CAM_Y2_PIO_BASE = 6,
  PIN_BLACK_CAL = 18,
  PIN_ZOOM = 19,
  FRAME_BYTES = FRAME_WIDTH * FRAME_HEIGHT * 2
};

/* The capture buffer belongs only to camera_task. The output buffer passes
 * between camera_task and usb_task by request/result messages. USB owns it
 * from an accepted transfer until completion or stream shutdown. */
static uint8_t frame_ov7670[FRAME_BYTES];
static uint8_t course_output[FRAME_BYTES];
static struct ov2640_config camera;

typedef struct { uint32_t generation; } frame_request;
typedef struct { uint32_t generation; int status; } frame_result;
typedef enum { CAMERA_CALIBRATE, CAMERA_TOGGLE_ZOOM } camera_command;
static QueueHandle_t request_queue;
static QueueHandle_t result_queue;
static QueueHandle_t command_queue;

/* Only aligned scalar status is shared with the LED task. All ISP state is
 * exclusively owned by camera_task; TinyUSB and stream state by usb_task. */
static volatile bool sensor_control_ok;
static volatile bool capture_ok;
static volatile uint32_t blink_interval_ms = 250;
static bool usb_frame_in_flight;
static uint32_t usb_interval_ms = 1000 / FRAME_RATE;

static void camera_task(void *arg);
static void usb_task(void *arg);
static void button_led_task(void *arg);

static void indicate_startup_failure(void)
{
  for (;;) {
    board_led_write(true);
    busy_wait_ms(100);
    board_led_write(false);
    busy_wait_ms(100);
  }
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *task_name)
{
  (void)task;
  (void)task_name;
  taskDISABLE_INTERRUPTS();
  indicate_startup_failure();
}

void vApplicationMallocFailedHook(void)
{
  taskDISABLE_INTERRUPTS();
  indicate_startup_failure();
}

int main(void)
{
  vreg_set_voltage(VREG_VOLTAGE_MAX);
  set_sys_clock_khz(120 * 1000, true);
  board_init();

  gpio_init(PIN_BLACK_CAL);
  gpio_set_dir(PIN_BLACK_CAL, GPIO_IN);
  gpio_pull_up(PIN_BLACK_CAL);
  gpio_init(PIN_ZOOM);
  gpio_set_dir(PIN_ZOOM, GPIO_IN);
  gpio_pull_up(PIN_ZOOM);

  camera.sccb = i2c0;
  camera.pin_sioc = PIN_CAM_SIOC;
  camera.pin_siod = PIN_CAM_SIOD;
  camera.pin_resetb = PIN_CAM_RESETB;
  camera.pin_xclk = PIN_CAM_XCLK;
  camera.pin_vsync = PIN_CAM_VSYNC;
  camera.pin_y2_pio_base = PIN_CAM_Y2_PIO_BASE;
  camera.pio = pio0;
  camera.pio_sm = 0;
  camera.dma_channel = 0;
  camera.image_buf = frame_ov7670;
  camera.image_buf_size = sizeof(frame_ov7670);

  request_queue = xQueueCreate(1, sizeof(frame_request));
  result_queue = xQueueCreate(1, sizeof(frame_result));
  command_queue = xQueueCreate(4, sizeof(camera_command));
  if (!request_queue || !result_queue || !command_queue) indicate_startup_failure();

  /* Stack depths are in FreeRTOS StackType_t words, not bytes. */
  if (xTaskCreate(usb_task, "usb", 1024, NULL, 3, NULL) != pdPASS ||
      xTaskCreate(camera_task, "camera", 1536, NULL, 2, NULL) != pdPASS ||
      xTaskCreate(button_led_task, "buttons", 512, NULL, 1, NULL) != pdPASS)
    indicate_startup_failure();

  vTaskStartScheduler();
  indicate_startup_failure();
}

/* These callbacks run in usb_task when tud_task_ext handles events. */
void tud_mount_cb(void) { blink_interval_ms = 1000; }
void tud_umount_cb(void) { blink_interval_ms = 250; }
void tud_suspend_cb(bool remote_wakeup_en)
{
  (void)remote_wakeup_en;
  blink_interval_ms = 2500;
}
void tud_resume_cb(void) { blink_interval_ms = 1000; }
void tud_video_frame_xfer_complete_cb(uint_fast8_t ctl_idx, uint_fast8_t stm_idx)
{
  (void)ctl_idx;
  (void)stm_idx;
  usb_frame_in_flight = false;
}
int tud_video_commit_cb(uint_fast8_t ctl_idx, uint_fast8_t stm_idx,
                        video_probe_and_commit_control_t const *parameters)
{
  uint32_t interval = parameters->dwFrameInterval / 10000u;
  (void)ctl_idx;
  (void)stm_idx;
  usb_interval_ms = interval ? interval : 1;
  return VIDEO_ERROR_NONE;
}

static void usb_task(void *arg)
{
  bool was_streaming = false;
  bool worker_busy = false;
  bool failed_submission = false;
  uint32_t generation = 0;
  uint32_t next_frame_ms = 0;
  (void)arg;

  tud_init(BOARD_TUD_RHPORT);
  for (;;) {
    frame_result result;
    bool streaming;
    uint32_t now;

    /* Nonblocking service lets this task also coordinate frame transfers.
     * No other task calls TinyUSB APIs. */
    tud_task_ext(0, false);
    streaming = tud_video_n_streaming(0, 0);
    now = board_millis();

    if (streaming != was_streaming) {
      ++generation;
      was_streaming = streaming;
      /* Closing the stream causes TinyUSB to drop its pointer without
       * necessarily invoking the transfer-complete callback. */
      if (!streaming) {
        usb_frame_in_flight = false;
        failed_submission = false;
      } else {
        next_frame_ms = now;
      }
    }

    if (xQueueReceive(result_queue, &result, 0) == pdTRUE) {
      worker_busy = false;
      if (streaming && result.generation == generation && result.status == 0 &&
          !usb_frame_in_flight && !failed_submission) {
        if (tud_video_n_frame_xfer(0, 0, course_output, sizeof(course_output))) {
          usb_frame_in_flight = true;
        } else {
          /* In this TinyUSB release even a failed initial endpoint submission
           * can retain the pointer. Do not reuse until stream shutdown. */
          failed_submission = true;
        }
      }
    }

    if (streaming && !worker_busy && !usb_frame_in_flight &&
        !failed_submission && (int32_t)(now - next_frame_ms) >= 0) {
      frame_request req = { generation };
      if (xQueueSend(request_queue, &req, 0) == pdTRUE) {
        worker_busy = true;
        next_frame_ms = now + usb_interval_ms;
      }
    }
    /* One tick prevents this high-priority task from starving camera work. */
    vTaskDelay(1);
  }
}

static void camera_task(void *arg)
{
  uint16_t exposure_code = 256;
  uint32_t aec_hold_until_ms = 0;
  unsigned aec_frame_count = 0;
  (void)arg;

  /* OV7670 initialization and SCCB access stay in this task. */
  ov2640_init(&camera);
  sensor_control_ok = course_sensor_init(&camera, exposure_code) == 0;
  capture_ok = true;

  for (;;) {
    camera_command command;
    frame_request req;
    while (xQueueReceive(command_queue, &command, 0) == pdTRUE) {
      if (command == CAMERA_CALIBRATE) {
        course_isp_request_black_calibration();
        aec_hold_until_ms = board_millis() + 5000;
      } else if (command == CAMERA_TOGGLE_ZOOM) {
        isp_config settings;
        if (course_isp_get_config(&settings) == 0) {
          settings.zoom_q8 = settings.zoom_q8 == 256 ? 512 : 256;
          (void)course_isp_set_config(&settings);
        }
      }
    }

    if (xQueueReceive(request_queue, &req, pdMS_TO_TICKS(20)) == pdTRUE) {
      frame_result result = { req.generation, -1 };
      isp_statistics stats;
      if (ov2640_capture_frame_timeout(&camera, 1000) == 0) {
        capture_ok = true;
        if (course_process_yuyv(frame_ov7670, course_output,
                                FRAME_WIDTH, FRAME_HEIGHT) == 0) {
          result.status = 0;
          if (sensor_control_ok &&
              (int32_t)(board_millis() - aec_hold_until_ms) >= 0 &&
              ++aec_frame_count >= 4 &&
              course_get_last_statistics(&stats) == 0) {
            uint32_t mean = (uint32_t)(stats.y_sum / stats.count);
            aec_frame_count = 0;
            if (mean < 112 || mean > 128) {
              uint16_t next = (uint16_t)isp_recommend_exposure(
                  &stats, exposure_code, 4, 1023, 120);
              if (next != exposure_code) {
                if (course_sensor_set_exposure(&camera, next) == 0)
                  exposure_code = next;
                else
                  sensor_control_ok = false;
              }
            }
          }
        }
      } else {
        capture_ok = false;
      }
      /* At most one frame is outstanding; USB always drains this queue,
       * including after a stream stop. */
      (void)xQueueSend(result_queue, &result, portMAX_DELAY);
      /* Permit the lower-priority controls task to run even when processing
       * and transfer take longer than the requested frame interval. */
      vTaskDelay(1);
    }
  }
}

static void button_led_task(void *arg)
{
  uint32_t last_cal = 0, last_zoom = 0, last_led = 0;
  bool cal_down = false, zoom_down = false, led = false;
  (void)arg;
  for (;;) {
    uint32_t now = board_millis();
    uint32_t period = sensor_control_ok && capture_ok ? blink_interval_ms : 100;
    bool cal = !gpio_get(PIN_BLACK_CAL);
    bool zoom = !gpio_get(PIN_ZOOM);

    if (cal && !cal_down && now - last_cal >= 300) {
      camera_command cmd = CAMERA_CALIBRATE;
      (void)xQueueSend(command_queue, &cmd, 0);
      last_cal = now;
    }
    if (zoom && !zoom_down && now - last_zoom >= 300) {
      camera_command cmd = CAMERA_TOGGLE_ZOOM;
      (void)xQueueSend(command_queue, &cmd, 0);
      last_zoom = now;
    }
    cal_down = cal;
    zoom_down = zoom;

    if (now - last_led >= period) {
      last_led = now;
      led = !led;
      board_led_write(led);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}
