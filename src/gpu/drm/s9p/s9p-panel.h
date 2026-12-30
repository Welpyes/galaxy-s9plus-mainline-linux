/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef S9P_PANEL_H
#define S9P_PANEL_H

#include <linux/types.h>

struct device;
struct s9p_panel;
struct s9p_dsu;
struct s9p_dsu_frame;
struct s9p_dsu_mode;

bool s9p_panel_dcs_enabled(void);
struct s9p_panel *s9p_panel_create(struct device *dev, void __iomem *dsim);
bool s9p_panel_supports_dsu(struct s9p_panel *pan);
int s9p_panel_switch_mode(struct s9p_panel *pan, struct s9p_dsu *dsu,
			  const struct s9p_dsu_frame *previous,
			  const struct s9p_dsu_mode *mode, dma_addr_t black);
int s9p_panel_set_mode_locked(struct s9p_panel *pan, const struct s9p_dsu_mode *mode);
void s9p_panel_disable(struct s9p_panel *pan, bool sleep);
void s9p_panel_wake(struct s9p_panel *pan);
void s9p_panel_enable(struct s9p_panel *pan);

#endif
