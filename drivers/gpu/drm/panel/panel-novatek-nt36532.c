// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2024 Luka Panio <lukapanio@gmail.com>

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_crtc.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>

/*
 * Supply order and inter-rail delays from the vendor dsi_panel_pwr_supply_M81
 * (upstream fix/v090-warm-reboot): up iovdd -> dvddbuck -> dvddldo -> vsp -> vsn,
 * down in reverse with RESX asserted low first.
 */
static const struct {
	const char *name;
	unsigned int post_on_ms;
	unsigned int post_off_ms;
} nt36532_supplies[] = {
	{ "vddio",    2, 2 },
	{ "dvddbuck", 0, 2 },
	{ "dvddldo",  2, 0 },
	{ "vsp",      2, 2 },
	{ "vsn",      2, 2 },
};

#if IS_BUILTIN(CONFIG_DRM_MSM)
extern int msm_dsi_manager_panel_power_cycle_quiesce(struct mipi_dsi_host *host,
						     bool quiesce);
#else
static inline int msm_dsi_manager_panel_power_cycle_quiesce(struct mipi_dsi_host *host,
							    bool quiesce)
{
	return 0;
}
#endif

struct nt36532 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
	const struct panel_desc *desc;
	struct drm_dsc_config dsc;
	struct regulator_bulk_data supplies[ARRAY_SIZE(nt36532_supplies)];
	struct gpio_desc *reset_gpio;
	bool owns_power;
	struct drm_connector *connector;
};

static inline struct nt36532 *
to_nt36532(struct drm_panel *panel)
{
	return container_of(panel, struct nt36532, panel);
}

struct panel_desc {
	unsigned long mode_flags;
	enum mipi_dsi_pixel_format format;
	const struct drm_display_mode *modes;
	unsigned int num_modes;

	const struct mipi_dsi_device_info dsi_info;
	int (*init_sequence)(struct nt36532 *ctx);
	void (*reset_sequence)(struct nt36532 *ctx);
	struct drm_dsc_config dsc;
};

static struct mipi_dsi_device *nt36532_cmd_dsi(struct nt36532 *ctx)
{
	return ctx->dsi[1] ?: ctx->dsi[0];
}

/*
 * RESX is active-low in DT. Logical 1 = asserted (physically LOW),
 * logical 0 = released (physically HIGH): assert, release, assert, release.
 */
static void pipa_reset(struct nt36532 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(12000, 13000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(12000, 13000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(12000, 13000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(12000, 13000);
}

static void yudi_reset(struct nt36532 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(15000, 16000);
}

static void nt36532_sleep_ms(unsigned int ms)
{
	if (ms)
		usleep_range(ms * 1000, ms * 1000 + 1000);
}

static int nt36532_power_on(struct nt36532 *ctx)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(nt36532_supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret < 0) {
			while (--i >= 0)
				regulator_disable(ctx->supplies[i].consumer);
			return ret;
		}
		nt36532_sleep_ms(nt36532_supplies[i].post_on_ms);
	}

	return 0;
}

static void nt36532_power_off(struct nt36532 *ctx)
{
	int i;

	/* Assert RESX (physically LOW) before dropping any rail. */
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	for (i = ARRAY_SIZE(nt36532_supplies) - 1; i >= 0; i--) {
		regulator_disable(ctx->supplies[i].consumer);
		nt36532_sleep_ms(nt36532_supplies[i].post_off_ms);
	}
}

static int pipa_init_sequence(struct nt36532 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = nt36532_cmd_dsi(ctx) };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x27);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde, 0x43);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x02);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_NOP, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SOFT_RESET, 0x84);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x05, 0x2d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x06, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x12, 0x2a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x15, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x16, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_ON, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_PARTIAL_ROWS, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_PARTIAL_COLUMNS, 0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x32, 0xfd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_SCROLL_AREA, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_TEAR_OFF, 0xf8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_TEAR_ON, 0xf5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_ADDRESS_MODE, 0xf3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_SCROLL_START, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_EXIT_IDLE_MODE, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_ENTER_IDLE_MODE, 0xf2);
	mipi_dsi_dcs_set_pixel_format_multi(&dsi_ctx, 0xef);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3b, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_3D_CONTROL, 0xe9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_GET_3D_CONTROL, 0xe5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_VSYNC_TIMING, 0xe5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x41, 0xe5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_COLUMN_ADDRESS, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_GET_SCANLINE, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x46, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x47, 0xe7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x48, 0xda);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x49, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4a, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4b, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4c, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4d, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4e, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4f, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x50, 0x79);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS, 0x5c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_GET_DISPLAY_BRIGHTNESS, 0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_GET_CONTROL_DISPLAY, 0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_PAGE_ADDRESS, 0x0e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x58, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x59, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5a, 0xf7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5b, 0xf3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5c, 0xef);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0xe3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5e, 0xd8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5f, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x61, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0xc8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x63, 0xb7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x64, 0xaa);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x66, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x67, 0xa8);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6d, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x32, 0x72);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x17, 0x11);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f, 0x57);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x1f, 0x1f, 0x1f, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x4d, 0x4d, 0x4d, 0x4d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x1e, 0x1e, 0x1e, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x6c, 0x6c, 0x6c, 0x6c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x1f, 0x1f, 0x1f, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x44, 0x44, 0x44, 0x44);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x6e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x6e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb, 0x6e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbe, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbf, 0x6e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf9, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x6e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x6e);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x7a, 0x5d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb, 0x77, 0x60);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92, 0x45, 0x00, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdb, 0x33);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x25);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_GET_ERROR_COUNT_ON_DSI, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x23, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x24, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_COLUMN_ADDRESS, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_PAGE_ADDRESS, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x42, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf6, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x48);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x04, 0x75);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x19, 0x10, 0x12, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1a, 0xc5, 0xa3, 0xa3, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1b, 0x0f, 0x11, 0x11, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0xe8, 0xc6, 0xc6, 0xc6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1e, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2a, 0x10, 0x12, 0x12, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2b, 0xc0, 0x9e, 0x9e, 0x9e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2f, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x30, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x32, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x33, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x34, 0x92);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x78);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x36, 0x96);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x37, 0x78);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x38, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3a, 0x45);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_VSYNC_TIMING, 0x47);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x41, 0x47);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x42, 0x47);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x45, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x46, 0x47);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x48, 0x47);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4a, 0x47);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81, 0xcc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84, 0x16, 0x16, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85, 0x26, 0x26, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b, 0xaa);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x99, 0x26, 0x26, 0x26, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9a, 0xb6, 0xb6, 0xb6, 0xb6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9b, 0x25, 0x25, 0x25, 0x25);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9c, 0xd4, 0xd4, 0xd4, 0xd4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9d, 0x26, 0x26, 0x26, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9e, 0xac, 0xac, 0xac, 0xac);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x27);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x01, 0xc1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x07, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x08, 0x3c, 0x0d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x0a, 0xeb, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x0c, 0x4b, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x0e, 0xeb, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x4b, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x14, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x76, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x77, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x79, 0x29);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x7e, 0x4e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80, 0xc9, 0x0c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81, 0x3d, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x82, 0xcb, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84, 0x92, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85, 0x36, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86, 0xcb, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x88, 0x92, 0x00);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x2a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x14, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1e, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa3, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc5, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc6, 0x16);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	{
		int vref = 120;
		if (ctx->connector && ctx->connector->state && ctx->connector->state->crtc &&
		    ctx->connector->state->crtc->state) {
			const struct drm_display_mode *am = &ctx->connector->state->crtc->state->adjusted_mode;
			if (am->clock)
				vref = drm_mode_vrefresh(am);
		}
		if (vref >= 140) {
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x00);
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x00);
		} else if (vref == 120 || vref == 60) {
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x40);
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x91);
		} else {
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x80);
			mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x00);
		}
	}
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x91,
			       0x89, 0x28, 0x00, 0x14, 0xd2, 0x00, 0x01, 0xf4,
			       0x01, 0xab, 0x00, 0x06, 0x05, 0x7a, 0x06, 0x1a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x92, 0x10, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3b, 0x03, 0xd8, 0x1a, 0x0a, 0x0a, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x0f, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 40);

	return dsi_ctx.accum_err;
}

static int yudi_init_sequence(struct nt36532 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = nt36532_cmd_dsi(ctx) };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x27);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xde, 0x43);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xdf, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x01, 0x84);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x05, 0x2d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x06, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x12, 0x2a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x15, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x16, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_PARTIAL_ROWS, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_PARTIAL_COLUMNS,
				     0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x32, 0xfd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x33, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x34, 0xf8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0xf5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_ADDRESS_MODE, 0xf3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x37, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x38, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x39, 0xf2);
	mipi_dsi_dcs_set_pixel_format_multi(&dsi_ctx, 0xef);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3b, 0xec);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_3D_CONTROL, 0xe9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3f, 0xe5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_VSYNC_TIMING, 0xe5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x41, 0xe5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2a, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_GET_SCANLINE, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x46, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x47, 0xe7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x48, 0xda);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x49, 0xcd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4a, 0xc0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4b, 0xb3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4c, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4d, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4e, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x4f, 0x95);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x50, 0x79);
	mipi_dsi_dcs_set_display_brightness_multi(&dsi_ctx, 0x005c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x52, 0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x54, 0x58);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2b, 0x0e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x58, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x59, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5a, 0xf7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5b, 0xf3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5c, 0xef);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0xe3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_CABC_MIN_BRIGHTNESS,
				     0xd8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5f, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x61, 0xd6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0xc8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x63, 0xb7);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x64, 0xaa);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x66, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x67, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x2a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc, 0x77, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x04, 0x6e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x8b, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x22);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x9f, 0x52);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x27);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x0e, 0x35, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_set_display_brightness_multi(&dsi_ctx, 0xff0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x24);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x27);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x13, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x14, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf4, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf6, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf9, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x17, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x46, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x32, 0x52);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x91);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3b,
				     0x03, 0x78, 0x1a, 0x0a, 0x0a, 0x00);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 100);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);

	return dsi_ctx.accum_err;
}

/*
 * All 7 factory DFPS refresh rates for Xiaomi Pad 6 Pro (liuqin m81_42_02_0b):
 * 120 Hz (preferred), 144 Hz, 90 Hz, 60 Hz, 50 Hz, 48 Hz, 30 Hz.
 * Lower rates use dfps_immediate_porch_mode_vfp (constant 120 Hz pixel clock,
 * extended VFP only) matching stock dtbo_a #15.
 */
#define PIPA_HTOTAL		(1800 + 200 + 4 + 92)
#define PIPA_CLK_120		(PIPA_HTOTAL * (2880 + 26 + 2 + 214) * 120 / 1000)
#define PIPA_CLK_144		(PIPA_HTOTAL * (2880 + 26 + 2 + 214) * 144 / 1000)

#define PIPA_MODE(_clk, _vfp, _flags) { \
	.clock = (_clk), \
	.hdisplay = 1800, \
	.hsync_start = 1800 + 200, \
	.hsync_end = 1800 + 200 + 4, \
	.htotal = PIPA_HTOTAL, \
	.vdisplay = 2880, \
	.vsync_start = 2880 + (_vfp), \
	.vsync_end = 2880 + (_vfp) + 2, \
	.vtotal = 2880 + (_vfp) + 2 + 214, \
	.width_mm = 148, \
	.height_mm = 237, \
	.type = DRM_MODE_TYPE_DRIVER | (_flags), \
}

static const struct drm_display_mode pipa_modes[] = {
	PIPA_MODE(PIPA_CLK_120, 26,   DRM_MODE_TYPE_PREFERRED), /* 120 Hz */
	PIPA_MODE(PIPA_CLK_144, 26,   0),                       /* 144 Hz */
	PIPA_MODE(PIPA_CLK_120, 1067, 0),                       /*  90 Hz */
	PIPA_MODE(PIPA_CLK_120, 3148, 0),                       /*  60 Hz */
	PIPA_MODE(PIPA_CLK_120, 4397, 0),                       /*  50 Hz */
	PIPA_MODE(PIPA_CLK_120, 4709, 0),                       /*  48 Hz */
	PIPA_MODE(PIPA_CLK_120, 9392, 0),                       /*  30 Hz */
};

static const struct drm_display_mode yudi_mode_120 = {
	.clock = 2 * (1440 + 65 + 10 + 38) * (1800 + 26 + 2 + 118) * 120 / 1000,
	.hdisplay = 2 * (1440),
	.hsync_start = 2 * (1440 + 65),
	.hsync_end = 2 * (1440 + 65 + 10),
	.htotal = 2 * (1440 + 65 + 10 + 38),
	.vdisplay = 1800,
	.vsync_start = 1800 + 26,
	.vsync_end = 1800 + 26 + 2,
	.vtotal = 1800 + 26 + 2 + 118,
	.width_mm = 301,
	.height_mm = 188,
	.type = DRM_MODE_TYPE_DRIVER,
};

static const struct panel_desc pipa_desc = {
	.dsi_info = {
		.type = "pipa",
		.channel = 0,
		.node = NULL,
	},
	.dsc = {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_height = 20,
		.slice_width = 450,
		/* Downstream sets this while parsing DT */
		.slice_count = 2,

		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4, /* 4 fractional bits */
		.block_pred_enable = true,
	},
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_CLOCK_NON_CONTINUOUS,
	.modes = pipa_modes,
	.num_modes = ARRAY_SIZE(pipa_modes),
	.init_sequence = pipa_init_sequence,
	.reset_sequence = pipa_reset
};

static const struct panel_desc yudi_desc = {
	.dsi_info = {
		.type = "yudi",
		.channel = 0,
		.node = NULL,
	},
	.dsc = {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_height = 20,
		.slice_width = 720,
		/* Downstream sets this while parsing DT */
		.slice_count = 2,

		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4, /* 4 fractional bits */
		.block_pred_enable = true,
	},
	.format = MIPI_DSI_FMT_RGB888,
	.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM,
	.modes = &yudi_mode_120,
	.num_modes = 1,
	.init_sequence = yudi_init_sequence,
	.reset_sequence = yudi_reset
};

static int nt36532_off(struct nt36532 *ctx)
{
	struct mipi_dsi_device *dsi = nt36532_cmd_dsi(ctx);
	struct device *dev = &dsi->dev;
	int ret;

	ret = mipi_dsi_dcs_set_display_off(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to set display off: %d\n", ret);
		return ret;
	}
	msleep(20);

	ret = mipi_dsi_dcs_enter_sleep_mode(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to enter sleep mode: %d\n", ret);
		return ret;
	}
	msleep(120);


	return 0;
}

static int nt36532_prepare(struct drm_panel *panel)
{
	struct nt36532 *ctx = to_nt36532(panel);
	struct mipi_dsi_device *dsi = nt36532_cmd_dsi(ctx);
	struct device *dev = &dsi->dev;
	struct drm_dsc_picture_parameter_set pps;
	int ret;

	/*
	 * First prepare after bootloader handoff: ABL leaves the panel powered
	 * and scanning out via regulator-boot-on. Take over the 5 rails, send
	 * DCS Display-Off (0x28) + Sleep-In (0x10) while RESX is still released,
	 * power all 5 rails down in exact reverse vendor order, and allow a full
	 * 50 ms capacitor discharge before cold-starting the DDIC.
	 */
	if (!ctx->owns_power) {
		int qret;

		ret = nt36532_power_on(ctx);
		if (ret < 0) {
			dev_err(dev, "Failed to take over regulators: %d\n", ret);
			return ret;
		}
		ctx->dsi[0]->mode_flags |= MIPI_DSI_MODE_LPM;
		if (ctx->dsi[1])
			ctx->dsi[1]->mode_flags |= MIPI_DSI_MODE_LPM;
		ret = nt36532_off(ctx);
		if (ret < 0)
			dev_info(dev, "Boot handoff DCS sleep-in returned %d (continuing power-cycle)\n", ret);
		/*
		 * Strict NT36532 power-off/on sequencing (V_MIPI <= VDDIO + 0.3 V):
		 * 1) Drop both DSI hosts + 7nm PHYs to LP-00 (0 V) BEFORE dropping rails.
		 * 2) Assert RESX LOW and power off all 5 rails in reverse vendor order.
		 * 3) Discharge 350 ms at 0 V across rails and all 20 MIPI lanes.
		 * 4) Power on all 5 rails in vendor order + 120 ms settle BEFORE raising
		 *    DSI PHYs back to LP-11, preventing ESD-clamp latchup (0xA0 0x01).
		 */
		qret = msm_dsi_manager_panel_power_cycle_quiesce(ctx->dsi[0]->host, true);
		if (qret)
			dev_warn(dev, "DSI quiesce during boot handoff failed: %d\n", qret);
		nt36532_power_off(ctx);
		msleep(350);
		ret = nt36532_power_on(ctx);
		if (ret < 0) {
			if (!qret)
				msm_dsi_manager_panel_power_cycle_quiesce(ctx->dsi[0]->host, false);
			dev_err(dev, "Failed to re-enable regulators: %d\n", ret);
			return ret;
		}
		msleep(120);
		if (!qret)
			msm_dsi_manager_panel_power_cycle_quiesce(ctx->dsi[0]->host, false);
		ctx->owns_power = true;
	} else {
		ret = nt36532_power_on(ctx);
		if (ret < 0) {
			dev_err(dev, "Failed to enable regulators: %d\n", ret);
			return ret;
		}
		msleep(120);
	}

	ctx->dsi[0]->mode_flags |= MIPI_DSI_MODE_LPM;
	if (ctx->dsi[1])
		ctx->dsi[1]->mode_flags |= MIPI_DSI_MODE_LPM;

	ctx->desc->reset_sequence(ctx);

	msleep(120);

	ret = ctx->desc->init_sequence(ctx);
	if (ret < 0) {
		dev_err(panel->dev, "failed to initialize panel: %d\n", ret);
		goto fail;
	}

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);

	ret = mipi_dsi_picture_parameter_set(dsi, &pps);
	if (ret < 0) {
		dev_err(panel->dev, "failed to transmit PPS: %d\n", ret);
		goto fail;
	}

	ret = mipi_dsi_compression_mode(dsi, true);
	if (ret < 0) {
		dev_err(dev, "failed to enable compression mode: %d\n", ret);
		goto fail;
	}

	msleep(120);

	return 0;

fail:
	nt36532_power_off(ctx);
	return ret;
}

static int nt36532_enable(struct drm_panel *panel)
{
	struct nt36532 *ctx = to_nt36532(panel);
	struct drm_dsc_picture_parameter_set pps;
	struct mipi_dsi_device *dsi = nt36532_cmd_dsi(ctx);
	struct device *dev = &dsi->dev;
	int ret;

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to set display on: %d\n", ret);
		return ret;
	}

	usleep_range(10000, 11000);

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);

	print_hex_dump(KERN_INFO, "DSC:", DUMP_PREFIX_NONE, 16,
	       1, (void *)&pps, sizeof(pps), false);

	ret = mipi_dsi_picture_parameter_set(dsi, &pps);
	if (ret < 0) {
		dev_err(panel->dev, "failed to transmit PPS: %d\n", ret);
		return ret;
	}

	msleep(28);

	return ret;
}

static int nt36532_disable(struct drm_panel *panel)
{
	struct nt36532 *ctx = to_nt36532(panel);
	struct device *dev = &ctx->dsi[0]->dev;
	int ret;

	ret = nt36532_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	return ret;
}

static int nt36532_unprepare(struct drm_panel *panel)
{
	struct nt36532 *ctx = to_nt36532(panel);

	ctx->dsi[0]->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (ctx->dsi[1])
		ctx->dsi[1]->mode_flags &= ~MIPI_DSI_MODE_LPM;

	nt36532_power_off(ctx);

	return 0;
}

static int nt36532_get_modes(struct drm_panel *panel,
					struct drm_connector *connector)
{
	struct nt36532 *ctx = to_nt36532(panel);
	struct drm_display_mode *mode;
	unsigned int i;
	int count = 0;

	ctx->connector = connector;

	for (i = 0; i < ctx->desc->num_modes; i++) {
		mode = drm_mode_duplicate(connector->dev, &ctx->desc->modes[i]);
		if (!mode)
			return -ENOMEM;
		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
		count++;
	}

	if (ctx->desc->num_modes) {
		connector->display_info.width_mm = ctx->desc->modes[0].width_mm;
		connector->display_info.height_mm = ctx->desc->modes[0].height_mm;
	}

	return count;
}

static const struct drm_panel_funcs nt36532_panel_funcs = {
	.prepare = nt36532_prepare,
	.enable = nt36532_enable,
	.disable = nt36532_disable,
	.unprepare = nt36532_unprepare,
	.get_modes = nt36532_get_modes,
};

static int nt36532_probe(struct mipi_dsi_device *dsi)
{
	struct mipi_dsi_host *dsi_sec_host;
	struct nt36532 *ctx;
	struct device *dev = &dsi->dev;
	struct device_node *dsi_sec;
	int ret, i;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(nt36532_supplies); i++)
		ctx->supplies[i].supply = nt36532_supplies[i].name;
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	/* Keep RESX deasserted (physically HIGH) until first prepare sends DCS Sleep-In. */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->desc = of_device_get_match_data(dev);
	if (!ctx->desc)
		return -ENODEV;

	dsi_sec = of_graph_get_remote_node(dsi->dev.of_node, 1, -1);

	if (dsi_sec) {
		const struct mipi_dsi_device_info info = { "nt36532", 0,
							   dsi_sec };

		dev_notice(dev, "Using Dual-DSI with OF node `%s`\n", dsi_sec->name);

		dsi_sec_host = of_find_mipi_dsi_host_by_node(dsi_sec);
		of_node_put(dsi_sec);
		if (!dsi_sec_host) {
			return dev_err_probe(dev, -EPROBE_DEFER,
					     "Cannot get secondary DSI host\n");
		}

		ctx->dsi[1] =
			devm_mipi_dsi_device_register_full(dev, dsi_sec_host, &info);
		if (IS_ERR(ctx->dsi[1])) {
			return dev_err_probe(dev, PTR_ERR(ctx->dsi[1]),
					     "Cannot get secondary DSI node\n");
		}

		mipi_dsi_set_drvdata(ctx->dsi[1], ctx);
	} else {
		dev_notice(dev, "Using Single-DSI\n");
	}

	ctx->dsi[0] = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	drm_panel_init(&ctx->panel, dev, &nt36532_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	drm_panel_add(&ctx->panel);

	memcpy(&ctx->dsc, &ctx->desc->dsc, sizeof(ctx->desc->dsc));

	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		if (!ctx->dsi[i])
			continue;
		/* This panel only supports DSC; unconditionally enable it */
		ctx->dsi[i]->dsc = &ctx->dsc;
		/* vendor packs two 450-px slices into each video packet */
		ctx->dsi[i]->dsc_slice_per_pkt = 2;

		ctx->dsi[i]->lanes = 4;
		ctx->dsi[i]->format = MIPI_DSI_FMT_RGB888;
		ctx->dsi[i]->mode_flags = ctx->desc->mode_flags;

		ret = devm_mipi_dsi_attach(dev, ctx->dsi[i]);

		if (ret < 0) {
			drm_panel_remove(&ctx->panel);
			return dev_err_probe(dev, ret,
					     "Failed to attach to DSI%d\n", i);
		}
	}

	return 0;
}

static void nt36532_remove(struct mipi_dsi_device *dsi)
{
	struct nt36532 *ctx = mipi_dsi_get_drvdata(dsi);
	drm_panel_remove(&ctx->panel);
}

static void nt36532_shutdown(struct mipi_dsi_device *dsi)
{
	struct nt36532 *ctx = mipi_dsi_get_drvdata(dsi);

	if (!ctx || dsi != ctx->dsi[0])
		return;

	/*
	 * Idempotent safety net after msm_kms_shutdown(): guarantee DCS
	 * Display-Off/Sleep-In, RESX physically LOW, all 5 rails off in exact
	 * reverse vendor order, and full capacitor discharge before PSCI reset.
	 */
	drm_panel_disable(&ctx->panel);
	drm_panel_unprepare(&ctx->panel);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	msleep(80);
}

static const struct of_device_id nt36532_of_match[] = {
	{
		.compatible = "xiaomi,pipa-nt36532",
		.data = &pipa_desc,
	},
	{
		.compatible = "xiaomi,yudi-nt36532",
		.data = &yudi_desc,
	},
	{},
};
MODULE_DEVICE_TABLE(of, nt36532_of_match);

static struct mipi_dsi_driver nt36532_driver = {
	.probe = nt36532_probe,
	.remove = nt36532_remove,
	.shutdown = nt36532_shutdown,
	.driver = {
		.name = "panel-nt36532",
		.of_match_table = nt36532_of_match,
	},
};
module_mipi_dsi_driver(nt36532_driver);

MODULE_AUTHOR("Luka Panio <luakapnio@gmail.com>");
MODULE_AUTHOR("Sophie 'Tyalie' Friedrich <kernel@flowerpot.me>");
MODULE_AUTHOR("Jens Reidel <adrian@travitia.xyz>");
MODULE_DESCRIPTION("DRM panel driver for the Novatek NT36532 Driver-IC");
MODULE_LICENSE("GPL");
