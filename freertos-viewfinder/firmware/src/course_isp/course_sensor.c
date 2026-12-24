#include "course_sensor.h"
#include "hardware/i2c.h"

/* SCCB address in 7-bit form. OV7670 uses 0x42/0x43 on the wire. */
#define SENSOR_ADDR 0x21u
#define REG_GAIN   0x00u
#define REG_VREF   0x03u
#define REG_COM1   0x04u
#define REG_AECHH  0x07u
#define REG_AECH   0x10u
#define REG_COM8   0x13u
#define REG_TSLB   0x3au
#define REG_COM13  0x3du
#define REG_COM16  0x41u
#define SCCB_TIMEOUT_US 50000u

static int sensor_write(struct ov2640_config *config, uint8_t reg, uint8_t value)
{
    uint8_t bytes[2] = {reg, value};
    return i2c_write_timeout_us(config->sccb, SENSOR_ADDR, bytes, 2, false,
                                SCCB_TIMEOUT_US) == 2 ? 0 : -1;
}

static int sensor_read(struct ov2640_config *config, uint8_t reg, uint8_t *value)
{
    if (i2c_write_timeout_us(config->sccb, SENSOR_ADDR, &reg, 1, false,
                             SCCB_TIMEOUT_US) != 1)
        return -1;
    return i2c_read_timeout_us(config->sccb, SENSOR_ADDR, value, 1, false,
                               SCCB_TIMEOUT_US) == 1 ? 0 : -1;
}

static int sensor_clear_bits(struct ov2640_config *config, uint8_t reg, uint8_t mask)
{
    uint8_t value;
    if (sensor_read(config, reg, &value) != 0) return -1;
    return sensor_write(config, reg, (uint8_t)(value & (uint8_t)~mask));
}

int course_sensor_set_exposure(struct ov2640_config *config, uint16_t exposure)
{
    uint8_t com1, aechh;
    if (!config || !config->sccb || exposure == 0) return -1;
    if (sensor_read(config, REG_COM1, &com1) != 0 ||
        sensor_read(config, REG_AECHH, &aechh) != 0) return -1;
    /* AEC[15:10] in AECHH[5:0], [9:2] in AECH[7:0], [1:0]
     * in COM1[1:0]. Multi-register writes are not atomic. */
    aechh = (uint8_t)((aechh & 0xc0u) | ((exposure >> 10) & 0x3fu));
    com1 = (uint8_t)((com1 & 0xfcu) | (exposure & 0x03u));
    if (sensor_write(config, REG_AECHH, aechh) != 0 ||
        sensor_write(config, REG_AECH, (uint8_t)(exposure >> 2)) != 0 ||
        sensor_write(config, REG_COM1, com1) != 0) return -1;
    return 0;
}

int course_sensor_init(struct ov2640_config *config, uint16_t exposure)
{
    if (!config || !config->sccb || exposure == 0) return -1;
    /* Clear COM8 AGC/AWB/AEC (bits 2:0); leave unrelated settings alone. */
    if (sensor_clear_bits(config, REG_COM8, 0x07u) != 0 ||
        /* Select YUYV ordering according to the upstream register comments;
         * validate against the real module with a known colour target. */
        sensor_clear_bits(config, REG_TSLB, 0x08u) != 0 ||
        sensor_clear_bits(config, REG_COM13, 0x02u) != 0 ||
        sensor_clear_bits(config, REG_COM13, 0x80u) != 0 ||
        sensor_clear_bits(config, REG_COM16, 0x08u) != 0 ||
        /* VREF[7:6] stores gain high bits; preserve window fields [5:0]. */
        sensor_clear_bits(config, REG_VREF, 0xc0u) != 0 ||
        sensor_write(config, REG_GAIN, 0x00u) != 0)
        return -1;
    return course_sensor_set_exposure(config, exposure);
}
