/*
 * Copyright (c) 2025 eden ariel
 * Copyright (c) 2020 Rohit Gujarathi
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT sharp_ls0xx_vcom

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(ls0xx, CONFIG_DISPLAY_LOG_LEVEL);

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/init.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/byteorder.h>

#include <display/ls0xx_vcom.h>

/* ==============================================================================
 * ZMK/Zephyr Sharp Memory Display Driver (Optimized)
 *
 * This driver includes several critical performance and battery optimizations:
 * 1. VCOM Inversion Duty Cycle: A strict 50% duty cycle is maintained during
 *    screen updates to prevent DC bias capacitive buildup.
 * 2. DMA Batching (USE_DMA_MODE): Frames are assembled in a single RAM buffer
 *    and transmitted via a single hardware DMA call, cutting CPU interrupts by >99%.
 * 3. Deep Sleep (PM_DEVICE): VCOM polling is entirely suspended during MCU
 *    system-level suspend, drastically reducing deep-sleep power consumption.
 * 4. Dual VCOM Intervals: Allows a fast VCOM refresh while active (to prevent
 *    flicker) and a slow refresh while idle (to save battery). With
 *    idle-after-ms the slow refresh is also used while content is static.
 * 5. Unchanged Line Skipping (skip-unchanged-lines): Lines that did not change
 *    since they were last sent are left out of each write.
 * ==============================================================================
 */

#if DT_INST_PROP(0, serial_vcom_inversion)
#define USE_VCOM_THREAD true
#elif DT_INST_NODE_HAS_PROP(0, extcomin_gpios)
#define USE_VCOM_THREAD true
#endif // DT_INST_PROP(0, serial_vcom_inversion)

#if DT_INST_PROP(0, dma_mode)
#define USE_DMA_MODE true
/* Mode byte, every line, then the trailing byte, so a whole frame is a single SPI transaction */
static uint8_t ls0xx_dma_buf[1 + LS0XX_PANEL_HEIGHT * LS0XX_BYTES_PER_LINE + 1];
#endif

#if DT_INST_PROP(0, skip_unchanged_lines)
#define USE_LINE_DIFF true
#define LS0XX_LINE_DATA_BYTES (LS0XX_PANEL_WIDTH / LS0XX_PIXELS_PER_BYTE)
/* Last pixel data sent for each panel line (before rotation), so unchanged lines can be skipped */
static uint8_t ls0xx_sent_lines[LS0XX_PANEL_HEIGHT][LS0XX_LINE_DATA_BYTES];
/* Lines whose panel memory is known to match ls0xx_sent_lines */
static ATOMIC_DEFINE(ls0xx_sent_valid, LS0XX_PANEL_HEIGHT);

/* Forget what the panel holds, e.g. after a clear or whenever its memory may have been lost */
static void ls0xx_invalidate_lines(void) {
    for (int i = 0; i < ARRAY_SIZE(ls0xx_sent_valid); i++) {
        atomic_clear(&ls0xx_sent_valid[i]);
    }
}


/* Panel lines are numbered from 1 */
static bool ls0xx_line_unchanged(uint16_t line, const uint8_t *data) {
    return atomic_test_bit(ls0xx_sent_valid, line - 1) &&
           memcmp(ls0xx_sent_lines[line - 1], data, LS0XX_LINE_DATA_BYTES) == 0;
}


static void ls0xx_record_line(uint16_t line, const uint8_t *data) {
    memcpy(ls0xx_sent_lines[line - 1], data, LS0XX_LINE_DATA_BYTES);
    atomic_set_bit(ls0xx_sent_valid, line - 1);
}


#endif

#define LS0XX_BUS_RETURN_DELAY_US 3
/* How long to wait before retrying a VCOM inversion when a frame transfer holds the bus */
#define LS0XX_VCOM_RETRY_MS 2

struct ls0xx_config {
    struct spi_dt_spec bus;
#if DT_INST_NODE_HAS_PROP(0, disp_en_gpios)
    struct gpio_dt_spec disp_en_gpio;
#endif
#if DT_INST_NODE_HAS_PROP(0, extcomin_gpios)
    struct gpio_dt_spec extcomin_gpio;
#endif
    int serial_vcom_int;
    int idle_vcom_int;
    int idle_after_ms;
};


/* This semaphore is added to prevent display refreshes from being interrupted
 by commands mid-refresh
 */
K_SEM_DEFINE(ls0xx_bus_sem, 0, 1);

static int ls0xx_blanking_off(const struct device *dev) {
#if DT_INST_NODE_HAS_PROP(0, disp_en_gpios)
    const struct ls0xx_config *config = dev->config;

    int ret = gpio_pin_set_dt(&config->disp_en_gpio, 1);
#else
    LOG_WRN("Unsupported");
    int ret = -ENOTSUP;
#endif
#ifdef USE_LINE_DIFF
    /* The panel may have lost power while blanked, so let the next frame resend every line */
    ls0xx_invalidate_lines();
#endif
#ifdef USE_VCOM_THREAD
    /* Screen is active: Switch to the faster serial_vcom_interval to prevent flicker */
    struct ls0xx_data *data = dev->data;
    const struct ls0xx_config *config_vcom = dev->config;
    data->blanked = false;
    data->last_write_ms = k_uptime_get();
    data->current_vcom_interval = config_vcom->serial_vcom_int;
    k_work_reschedule(&data->vcom_toggle_work, K_MSEC(data->current_vcom_interval));
#endif
    return ret;
}


static int ls0xx_blanking_on(const struct device *dev) {
#if DT_INST_NODE_HAS_PROP(0, disp_en_gpios)
    const struct ls0xx_config *config = dev->config;

    int ret = gpio_pin_set_dt(&config->disp_en_gpio, 0);
#else
    LOG_WRN("Unsupported");
    int ret = -ENOTSUP;
#endif
#ifdef USE_VCOM_THREAD
    /* Screen is idle: Switch to the slower idle_vcom_interval to save battery
     * since flickering is much less noticeable on a blank screen.
     */
    struct ls0xx_data *data = dev->data;
    const struct ls0xx_config *config_vcom = dev->config;
    data->blanked = true;
    data->current_vcom_interval = config_vcom->idle_vcom_int;
    k_work_reschedule(&data->vcom_toggle_work, K_MSEC(data->current_vcom_interval));
#endif
    return ret;
}


/* Applies the current VCOM state to a mode byte when the driver handles serial VCOM inversion */
static inline uint8_t ls0xx_mode_byte(const struct device *dev, uint8_t mode) {
#if DT_INST_PROP(0, serial_vcom_inversion)
    struct ls0xx_data *data = dev->data;
    mode &= ~LS0XX_BIT_VCOM;
    mode |= data->vcom_state ? LS0XX_BIT_VCOM : 0;
#else
    ARG_UNUSED(dev);
#endif // DT_INST_PROP(0, serial_vcom_inversion)
    return mode;
}


static int ls0xx_cmd(const struct device *dev, uint8_t *buf, uint8_t len) {
    int ret;
    ret = 0;
    const struct ls0xx_config *config = dev->config;
    struct spi_buf cmd_buf = {.buf = buf, .len = len};
    struct spi_buf_set buf_set = {.buffers = &cmd_buf, .count = 1};
    buf[0] = ls0xx_mode_byte(dev, buf[0]);
    ret = spi_write_dt(&config->bus, &buf_set);
    return ret;
}


#ifdef USE_VCOM_THREAD
/* Driver will handle VCOM toggling */
static void ls0xx_vcom_toggle_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct ls0xx_data *data = CONTAINER_OF(dwork, struct ls0xx_data, vcom_toggle_work);
    const struct device *dev = DEVICE_DT_INST_GET(0);
    const struct ls0xx_config *config = dev->config;

#if DT_INST_NODE_HAS_PROP(0, extcomin_gpios)
    gpio_pin_toggle_dt(&config->extcomin_gpio);
    k_usleep(3);
    gpio_pin_toggle_dt(&config->extcomin_gpio);
#elif DT_INST_PROP(0, serial_vcom_inversion)
    /* Ensure a strict 50% duty cycle for the VCOM bit.
     * We toggle our internal vcom_state ONLY inside this timer, decoupling it
     * from the erratic screen-update frequency. This prevents DC bias from
     * building up when the user types rapidly.
     *
     * This runs on the system work queue, so never wait for a frame transfer to finish (that would stall key
     * processing for the length of the transfer). Retry shortly instead, and only flip the state once it is sent.
     */
    if (k_sem_take(&ls0xx_bus_sem, K_NO_WAIT) != 0) {
        k_work_reschedule(&data->vcom_toggle_work, K_MSEC(LS0XX_VCOM_RETRY_MS));
        return;
    }
    data->vcom_state = !data->vcom_state;
    uint8_t empty_cmd[2] = {0, 0};
    /* Send empty command to toggle VCOM */
    ls0xx_cmd(dev, empty_cmd, sizeof(empty_cmd));
    /* Sleep before giving semaphore based on errors in testing
     * Uses busy_wait instead of k_sleep to ensure precise microsecond hold
     * times without context switching overhead.
     */
    k_busy_wait(LS0XX_BUS_RETURN_DELAY_US);
    spi_release_dt(&config->bus);
    k_sem_give(&ls0xx_bus_sem);
#endif // DT_INST_NODE_HAS_PROP(0, extcomin_gpios)

    /* Static content flickers far less, so drop to the idle interval once nothing has been drawn for a while.
     * Switching only happens here, right after an inversion, so both polarities keep equal time.
     */
    if (config->idle_after_ms > 0 && !data->blanked && k_uptime_get() - data->last_write_ms > config->idle_after_ms) {
        data->current_vcom_interval = config->idle_vcom_int;
    }
    k_work_reschedule(&data->vcom_toggle_work, K_MSEC(data->current_vcom_interval));
}


/* Content is changing again: return to the active interval now rather than at the next idle inversion */
static void ls0xx_note_frame_sent(const struct device *dev) {
    struct ls0xx_data *data = dev->data;
    const struct ls0xx_config *config = dev->config;

    data->last_write_ms = k_uptime_get();
    if (config->idle_after_ms > 0 && !data->blanked && data->current_vcom_interval != config->serial_vcom_int) {
        data->current_vcom_interval = config->serial_vcom_int;
        k_work_reschedule(&data->vcom_toggle_work, K_MSEC(data->current_vcom_interval));
    }
}


#endif // USE_VCOM_THREAD

static int ls0xx_clear(const struct device *dev) {
    const struct ls0xx_config *config = dev->config;
    uint8_t clear_cmd[2] = {LS0XX_BIT_CLEAR, 0};
    int err;
#ifdef USE_LINE_DIFF
    ls0xx_invalidate_lines();
#endif
    if (k_sem_take(&ls0xx_bus_sem, K_MSEC(240)) == 0) {
        err = ls0xx_cmd(dev, clear_cmd, sizeof(clear_cmd));
        k_busy_wait(LS0XX_BUS_RETURN_DELAY_US);
        spi_release_dt(&config->bus);
        k_sem_give(&ls0xx_bus_sem);
    } else {
        LOG_ERR("memory display semaphore not available - data");
        err = -EBUSY;
    }
    return err;
}


/* ARMv7-M (e.g. nRF52 Cortex-M4) and ARMv8-M mainline reverse all 32 bits in a single RBIT instruction */
#if defined(__ARM_ARCH_7M__) || defined(__ARM_ARCH_7EM__) || defined(__ARM_ARCH_8M_MAIN__)
#define LS0XX_HAS_RBIT 1

static inline uint32_t ls0xx_rbit(uint32_t x) {
    uint32_t result;
    __asm__("rbit %0, %1" : "=r"(result) : "r"(x));
    return result;
}


#endif


static inline uint8_t reverse_byte(uint8_t b) {
#ifdef LS0XX_HAS_RBIT
    return ls0xx_rbit(b) >> 24;
#else
    b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
    b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
    b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
    return b;
#endif
}


static inline uint32_t ls0xx_bitreverse32(uint32_t x) {
#ifdef LS0XX_HAS_RBIT
    return ls0xx_rbit(x);
#else
    x = (((x & 0xaaaaaaaa) >> 1) | ((x & 0x55555555) << 1));
    x = (((x & 0xcccccccc) >> 2) | ((x & 0x33333333) << 2));
    x = (((x & 0xf0f0f0f0) >> 4) | ((x & 0x0f0f0f0f) << 4));
    x = (((x & 0xff00ff00) >> 8) | ((x & 0x00ff00ff) << 8));
    return ((x >> 16) | (x << 16));
#endif
}


static int ls0xx_update_display(const struct device *dev, uint16_t start_line, uint16_t num_lines,
                                const uint8_t *data) {
    const struct ls0xx_config *config = dev->config;
#ifndef USE_DMA_MODE
    uint8_t write_cmd[1] = {LS0XX_BIT_WRITECMD};
    /* Line number, pixel data and dummy byte packed together so each line is a single SPI buffer */
    uint8_t line_tx[LS0XX_BYTES_PER_LINE];
    uint8_t *row_buf = &line_tx[1];
    struct spi_buf line_buf = {.buf = line_tx, .len = sizeof(line_tx)};
    struct spi_buf_set line_set = {.buffers = &line_buf, .count = 1};
    line_tx[sizeof(line_tx) - 1] = 27; /* Dummy byte */
#endif
    int err;

    int bytes_per_line = LS0XX_PANEL_WIDTH / LS0XX_PIXELS_PER_BYTE;

    LOG_DBG("Lines %d to %d", start_line, start_line + num_lines - 1);

#ifdef USE_LINE_DIFF
    /* LVGL redraws whole areas even when few pixels change; skip the bus entirely if nothing did */
    bool any_changed = false;
    for (int i = 0; i < num_lines && !any_changed; i++) {
        any_changed = !ls0xx_line_unchanged(start_line + i, data + i * bytes_per_line);
    }
    if (!any_changed) {
        return 0;
    }
#endif

    if (k_sem_take(&ls0xx_bus_sem, K_MSEC(240)) == 0) {
#ifdef USE_DMA_MODE
        /* =========================================================================
         * DMA BATCHING OPTIMIZATION
         * Instead of sending 168 individual SPI transactions (one for each line),
         * we assemble the entire frame, including the leading mode byte and the
         * trailing byte, in a contiguous block of SRAM (ls0xx_dma_buf) and send it
         * via a single spi_write_dt call. This cuts Zephyr CPU API overhead by
         * >99%, allowing the CPU to sleep during the DMA transfer.
         * =========================================================================
         */
        int tx_line_len = bytes_per_line + 2;
        ls0xx_dma_buf[0] = ls0xx_mode_byte(dev, LS0XX_BIT_WRITECMD);
        int packed_lines = 0;
        for (int i = 0; i < num_lines; i++, data += bytes_per_line) {
            uint16_t current_logical_line = start_line + i;
#ifdef USE_LINE_DIFF
            /* Each line carries its own address, so unchanged lines can simply be left out */
            if (ls0xx_line_unchanged(current_logical_line, data)) {
                continue;
            }
            ls0xx_record_line(current_logical_line, data);
#endif
            uint8_t *dest = &ls0xx_dma_buf[1 + packed_lines++ * tx_line_len];

#if DT_INST_PROP(0, rotate_180)
            dest[0] = LS0XX_PANEL_HEIGHT - current_logical_line + 1;
            int words = bytes_per_line / 4;
            for (int j = 0; j < words; j++) {
                uint32_t val;
                memcpy(&val, data + bytes_per_line - 4 - (j * 4), 4);
                val = ls0xx_bitreverse32(val);
                memcpy(dest + 1 + (j * 4), &val, 4);
            }
            for (int j = words * 4; j < bytes_per_line; j++) {
                dest[1 + j] = reverse_byte(data[bytes_per_line - 1 - j]);
            }
#else
            dest[0] = current_logical_line;
            memcpy(dest + 1, data, bytes_per_line);
#endif
            dest[1 + bytes_per_line] = 0; /* Dummy byte */
        }

        /* Trailing 8 bits for the last line, these can be any bits */
        size_t tx_len = 1 + packed_lines * tx_line_len;
        ls0xx_dma_buf[tx_len++] = 0;

        struct spi_buf dma_spi_buf = {.buf = ls0xx_dma_buf, .len = tx_len};
        struct spi_buf_set dma_line_set = {.buffers = &dma_spi_buf, .count = 1};
        err = spi_write_dt(&config->bus, &dma_line_set);
#else
        err = ls0xx_cmd(dev, write_cmd, sizeof(write_cmd));
        for (int i = 0; i < num_lines; i++, data += bytes_per_line) {
            uint16_t current_logical_line = start_line + i;
#ifdef USE_LINE_DIFF
            if (ls0xx_line_unchanged(current_logical_line, data)) {
                continue;
            }
            ls0xx_record_line(current_logical_line, data);
#endif

#if DT_INST_PROP(0, rotate_180)
            line_tx[0] = LS0XX_PANEL_HEIGHT - current_logical_line + 1;
            /* Hardware accelerated bit/byte reversal using RBIT */
            int words = bytes_per_line / 4;
            for (int j = 0; j < words; j++) {
                uint32_t val;
                memcpy(&val, data + bytes_per_line - 4 - (j * 4), 4);
                val = ls0xx_bitreverse32(val);
                memcpy(row_buf + (j * 4), &val, 4);
            }
            /* Handle remaining bytes if width is not a multiple of 32 bits */
            for (int j = words * 4; j < bytes_per_line; j++) {
                row_buf[j] = reverse_byte(data[bytes_per_line - 1 - j]);
            }
#else
            line_tx[0] = current_logical_line;
            memcpy(row_buf, data, bytes_per_line);
#endif

            err |= spi_write_dt(&config->bus, &line_set);
        }

        /* Send another trailing 8 bits for the last line
         * These can be any bits, it does not matter
         * just reusing the write_cmd buffer
         */
        err |= ls0xx_cmd(dev, write_cmd, sizeof(write_cmd));
#endif
#ifdef USE_LINE_DIFF
        /* The lines were recorded as sent before the transfer, so don't trust them if it failed */
        if (err) {
            ls0xx_invalidate_lines();
        }
#endif
        k_busy_wait(LS0XX_BUS_RETURN_DELAY_US);
        spi_release_dt(&config->bus);
        k_sem_give(&ls0xx_bus_sem);
#ifdef USE_VCOM_THREAD
        if (err == 0) {
            ls0xx_note_frame_sent(dev);
        }
#endif
    } else {
        LOG_ERR("memory display semaphore not available - refresh data");
        err = -EBUSY;
    }
    /* The VCOM timer is deliberately not rescheduled here: writes do not invert VCOM, so pushing the
     * next inversion back on every frame would starve it during rapid updates and unbalance the duty cycle.
     */
    return err;
}


/* Buffer width should be equal to display width */
static int ls0xx_write(const struct device *dev, const uint16_t x, const uint16_t y,
                       const struct display_buffer_descriptor *desc, const void *buf) {
    LOG_DBG("X: %d, Y: %d, W: %d, H: %d", x, y, desc->width, desc->height);
    if (buf == NULL) {
        LOG_WRN("Display buffer is not available");
        return -EINVAL;
    }

    if (desc->width != LS0XX_PANEL_WIDTH) {
        LOG_ERR("Width not a multiple of %d", LS0XX_PANEL_WIDTH);
        return -EINVAL;
    }

    if (desc->pitch != desc->width) {
        LOG_ERR("Unsupported mode");
        return -ENOTSUP;
    }

    if ((y + desc->height) > LS0XX_PANEL_HEIGHT) {
        LOG_ERR("Buffer out of bounds (height)");
        return -EINVAL;
    }

    if (x != 0) {
        LOG_ERR("X-coordinate has to be 0");
        return -EINVAL;
    }

    /* Adding 1 since line numbering on the display starts with 1 */
    return ls0xx_update_display(dev, y + 1, desc->height, buf);
}


static int ls0xx_read(const struct device *dev, const uint16_t x, const uint16_t y,
                      const struct display_buffer_descriptor *desc, void *buf) {
    LOG_ERR("not supported");
    return -ENOTSUP;
}


static void *ls0xx_get_framebuffer(const struct device *dev) {
    LOG_ERR("not supported");
    return NULL;
}


static int ls0xx_set_brightness(const struct device *dev, const uint8_t brightness) {
    LOG_WRN("not supported");
    return -ENOTSUP;
}


static int ls0xx_set_contrast(const struct device *dev, uint8_t contrast) {
    LOG_WRN("not supported");
    return -ENOTSUP;
}


static void ls0xx_get_capabilities(const struct device *dev, struct display_capabilities *caps) {
    memset(caps, 0, sizeof(struct display_capabilities));
    caps->x_resolution = LS0XX_PANEL_WIDTH;
    caps->y_resolution = LS0XX_PANEL_HEIGHT;
    caps->supported_pixel_formats = PIXEL_FORMAT_MONO01;
    caps->current_pixel_format = PIXEL_FORMAT_MONO01;
    caps->screen_info = SCREEN_INFO_X_ALIGNMENT_WIDTH;
}


static int ls0xx_set_orientation(const struct device *dev, const enum display_orientation orientation) {
    LOG_ERR("Unsupported");
    return -ENOTSUP;
}


static int ls0xx_set_pixel_format(const struct device *dev, const enum display_pixel_format pf) {
    if (pf == PIXEL_FORMAT_MONO01) {
        return 0;
    }

    LOG_ERR("not supported");
    return -ENOTSUP;
}


static int ls0xx_init(const struct device *dev) {
    const struct ls0xx_config *config = dev->config;
    struct ls0xx_data *data = dev->data;

    if (!spi_is_ready_dt(&config->bus)) {
        LOG_ERR("SPI bus %s not ready", config->bus.bus->name);
        return -ENODEV;
    }

#if DT_INST_NODE_HAS_PROP(0, disp_en_gpios)
    if (!gpio_is_ready_dt(&config->disp_en_gpio)) {
        LOG_ERR("DISP port device not ready");
        return -ENODEV;
    }
    LOG_INF("Configuring DISP pin to OUTPUT_HIGH");
    gpio_pin_configure_dt(&config->disp_en_gpio, GPIO_OUTPUT_HIGH);
#endif

#if DT_INST_NODE_HAS_PROP(0, extcomin_gpios)
    if (!gpio_is_ready_dt(&config->extcomin_gpio)) {
        LOG_ERR("EXTCOMIN port device not ready");
        return -ENODEV;
    }
    LOG_INF("Configuring EXTCOMIN pin");
    gpio_pin_configure_dt(&config->extcomin_gpio, GPIO_OUTPUT_LOW);
#endif /* DT_INST_NODE_HAS_PROP(0, extcomin_gpios) */
    data->vcom_state = false;
    /* Give the semaphore to allow bus access */
    k_sem_give(&ls0xx_bus_sem);
#ifdef USE_VCOM_THREAD
    /* Initialize dynamic VCOM toggling */
    k_work_init_delayable(&data->vcom_toggle_work, ls0xx_vcom_toggle_handler);
    data->current_vcom_interval = config->serial_vcom_int;
    data->last_write_ms = k_uptime_get();
    k_work_reschedule(&data->vcom_toggle_work, K_MSEC(data->current_vcom_interval));
#endif // USE_VCOM_THREAD

    /* Clear display else it shows random data */
    return ls0xx_clear(dev);
}


static struct ls0xx_data ls0xx_data;

static const struct ls0xx_config ls0xx_config = {
    .bus = SPI_DT_SPEC_INST_GET(
        0, SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_LSB | SPI_CS_ACTIVE_HIGH | SPI_HOLD_ON_CS | SPI_LOCK_ON,
        0),
#if DT_INST_NODE_HAS_PROP(0, disp_en_gpios)
    .disp_en_gpio = GPIO_DT_SPEC_INST_GET(0, disp_en_gpios),
#endif
#if DT_INST_NODE_HAS_PROP(0, extcomin_gpios)
    .extcomin_gpio = GPIO_DT_SPEC_INST_GET(0, extcomin_gpios),
#endif
#if DT_INST_PROP(0, serial_vcom_inversion)
    .serial_vcom_int = DT_INST_PROP_OR(0, serial_vcom_interval, LS0XX_MAX_VCOM_MSEC),
#elif DT_INST_NODE_HAS_PROP(0, extcomin_gpios)
    .serial_vcom_int = 1000 / DT_INST_PROP(0, extcomin_frequency),
#endif
    .idle_vcom_int = DT_INST_PROP_OR(0, idle_vcom_interval, 1000),
    .idle_after_ms = DT_INST_PROP_OR(0, idle_after_ms, 0)};


static struct display_driver_api ls0xx_driver_api = {
    .blanking_on = ls0xx_blanking_on,
    .blanking_off = ls0xx_blanking_off,
    .write = ls0xx_write,
    .read = ls0xx_read,
    .get_framebuffer = ls0xx_get_framebuffer,
    .set_brightness = ls0xx_set_brightness,
    .set_contrast = ls0xx_set_contrast,
    .get_capabilities = ls0xx_get_capabilities,
    .set_pixel_format = ls0xx_set_pixel_format,
    .set_orientation = ls0xx_set_orientation,
};


#ifdef CONFIG_PM_DEVICE
static int ls0xx_pm_action(const struct device *dev, enum pm_device_action action) {
    struct ls0xx_data *data = dev->data;

    switch (action) {
    case PM_DEVICE_ACTION_SUSPEND:
#ifdef USE_VCOM_THREAD
        /* Stop firing VCOM interrupts when the entire MCU is put into deep sleep
         * to prevent the timer from repeatedly waking the CPU and draining battery.
         */
        k_work_cancel_delayable(&data->vcom_toggle_work);
#endif
        break;
    case PM_DEVICE_ACTION_RESUME:
#ifdef USE_LINE_DIFF
        /* The panel may have lost power while suspended */
        ls0xx_invalidate_lines();
#endif
#ifdef USE_VCOM_THREAD
        /* Resume VCOM toggling when MCU wakes up */
        k_work_reschedule(&data->vcom_toggle_work, K_MSEC(data->current_vcom_interval));
#endif
        break;
    default:
        return -ENOTSUP;
    }
    return 0;
}


#endif /* CONFIG_PM_DEVICE */

PM_DEVICE_DT_INST_DEFINE(0, ls0xx_pm_action);

DEVICE_DT_INST_DEFINE(0, ls0xx_init, PM_DEVICE_DT_INST_GET(0), &ls0xx_data, &ls0xx_config, POST_KERNEL,
                      CONFIG_DISPLAY_INIT_PRIORITY, &ls0xx_driver_api);
