/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef DRM_DISPLAY_MARTINI_DSI_H
#define DRM_DISPLAY_MARTINI_DSI_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct drm_panel;
struct mipi_dsi_host;
struct mipi_dsi_msg;

/* Vendor callbacks share the DSI host lifetime without a module dependency cycle. */
struct martini_dsi_panel_ops {
	int (*set_refresh)(struct drm_panel *panel, bool enabled);
	bool (*frame_pending)(struct drm_panel *panel);
	void (*frame_done)(struct drm_panel *panel);
};

#if IS_REACHABLE(CONFIG_DRM_MSM) && IS_ENABLED(CONFIG_DRM_MSM_DSI)
int msm_dsi_martini_transfer_lp_group(struct mipi_dsi_host *host,
                                      const struct mipi_dsi_msg *msgs,
                                      unsigned int count);
int msm_dsi_martini_register_panel(struct mipi_dsi_host *host, struct drm_panel *panel,
				 const struct martini_dsi_panel_ops *ops);
void msm_dsi_martini_unregister_panel(struct mipi_dsi_host *host, struct drm_panel *panel);
#else
static inline int
msm_dsi_martini_transfer_lp_group(struct mipi_dsi_host *host,
                                 const struct mipi_dsi_msg *msgs,
                                 unsigned int count)
{
    return -EOPNOTSUPP;
}
static inline int
msm_dsi_martini_register_panel(struct mipi_dsi_host *host, struct drm_panel *panel,
			      const struct martini_dsi_panel_ops *ops)
{
	return -EOPNOTSUPP;
}

static inline void
msm_dsi_martini_unregister_panel(struct mipi_dsi_host *host, struct drm_panel *panel)
{
}
#endif

#endif
