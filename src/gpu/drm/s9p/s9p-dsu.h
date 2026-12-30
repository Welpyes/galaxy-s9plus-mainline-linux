/* SPDX-License-Identifier: GPL-2.0 */
#ifndef S9P_DSU_H
#define S9P_DSU_H

#include <linux/types.h>

struct device;
struct s9p_panel;

struct s9p_dsu_mode {
	u32 width, height;
	u32 slice_height;
	u32 underrun;
	u16 decoder_delay;
	u16 scale_inc, scale_dec;
	u16 nfl_bpg, slice_bpg;
	u8 scaler;
};

struct s9p_dsu_frame {
	const struct s9p_dsu_mode *mode;
	dma_addr_t address;
	u32 pitch;
};

struct s9p_dsu {
	struct device *dev;
	void __iomem *decon;
	void __iomem *dsim;
	void __iomem *idma;
	void __iomem *dpp;
	unsigned int win;
	u32 native_underrun;
};

#define S9P_BLACK_BYTES (1440 * 2960 * 4 + 64)

extern const struct s9p_dsu_mode s9p_native_mode;
const struct s9p_dsu_mode *s9p_dsu_find_mode(unsigned int width);

/* DSU owns controller startup; the native fallback keeps the bootloader-only flip path. */
int s9p_dsu_queue_frame(struct device *dev, void __iomem *decon,
			void __iomem *idma, unsigned int win, dma_addr_t address,
			u32 source);

/* NULL previous means bootloader takeover. 1 = switched, 0 = previous mode
 * retained/restored, negative = restoration failed; never scan out a mismatched FB.
 */
int s9p_dsu_switch_locked(struct s9p_dsu *dsu, struct s9p_panel *panel,
			  const struct s9p_dsu_frame *previous,
			  const struct s9p_dsu_mode *mode, dma_addr_t black);

#endif
