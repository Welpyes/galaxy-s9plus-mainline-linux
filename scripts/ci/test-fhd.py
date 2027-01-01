#!/usr/bin/env python3
"""Exercise STAR2 atomic modesets, boot handover and recovery against simulated hardware."""
from pathlib import Path
import re
import subprocess
import tempfile


PROJECT = Path(__file__).resolve().parents[2]
SOURCE = PROJECT / 'src/gpu/drm/s9p'


def function(file, signature):
    text = (SOURCE / file).read_text()
    start = text.index(signature)
    return text[start:text.index('\n}', start) + 2] + '\n'


header = (SOURCE / 's9p-panel.c').read_text()
keys = header[header.index('static const u8 s9p_panel_key1_enable'):header.index('struct s9p_panel {')]
host = '\n'.join(line for line in (SOURCE / 's9p-dsu.c').read_text().splitlines()
                 if not line.startswith('#include'))
dsu_header = '\n'.join(line for line in (SOURCE / 's9p-dsu.h').read_text().splitlines()
                       if not line.startswith('#include'))
code = r'''
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;
typedef int64_t s64;
#define __iomem
#define U32_MAX UINT32_MAX
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a)/sizeof(*(a)))
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((uint64_t)(x)>>32))
#define dev_warn(dev,...) do { if (0) fprintf(stderr,__VA_ARGS__); (void)(dev); } while(0)
#define dev_info(...) ((void)0)
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
#define mutex_lock(x) assert((*(x))++==0)
#define mutex_unlock(x) assert((*(x))--==1)
#define lockdep_assert_held(x) assert(*(x)==1)
#define wmb() ((void)0)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x)=(v))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define PANEL_W 1440
#define MIPI_DCS_SET_COLUMN_ADDRESS 0x2a
#define MIPI_DCS_SET_PAGE_ADDRESS 0x2b
#define MIPI_DCS_SET_TEAR_ON 0x35
#define MIPI_DSI_COMPRESSION_MODE 0x07
#define MIPI_DSI_PICTURE_PARAMETER_SET 0x0a
#define MIPI_DCS_SET_DISPLAY_OFF 0x28
#define MIPI_DCS_SET_DISPLAY_ON 0x29
#define MIPI_DCS_ENTER_SLEEP_MODE 0x10
#define MIPI_DCS_EXIT_SLEEP_MODE 0x11
struct device {int unused;};
static void put_unaligned_be16(u16 value,u8 *p) {p[0]=value>>8;p[1]=value;}
'''
code += dsu_header + '\n'
code += r'''
struct s9p_panel {
    struct device *dev;
    const struct s9p_dsu_mode *mode;
    bool asleep, panel_enabled, panel_greenfix;
    u32 panel_id;
    int lock, written_brightness;
    unsigned int panel_brightness;
    s64 sleep_time;
    void *reset, *ready;
};
static u32 d[0x10000/4], i[0x1000/4], s[0x100/4];
static u32 g0[0x1000/4], saved_g0[ARRAY_SIZE(g0)];
static int dpp_reads, dpp_writes, reject_dpp, busy_dpp, stale_crop, mismatched_frame;
static u32 saved_d[ARRAY_SIZE(d)], saved_i[ARRAY_SIZE(i)], saved_s[ARRAY_SIZE(s)];
static int writes, packets, fail_packet, fail_twice, failed, fail_latch, latches;
static int bad_frame, reject_host_write, quiesce_fail, drains_stuck, lose_idle;
static bool geometry_while_running;
static int stops, starts, instant_stops, stop_timeout, stop_fault, start_fault;
static int stuck_dma_shadow;
static int frame_clears, no_dsim_frame, consume_decon_done;
static int fail_followup, followups, irq_enabled, vblank_enabled;
static int bad_followup_frame, stale_followup_address, busy_frame;
static bool packet_seen, in_transaction;
static void (*frame_start_hook)(void);
static void (*shadow_read_hook)(void);
static int flip_stale;
static s64 now;
static int resets, clocks;
static u8 last_pps[128], last_scaler[6], last_caset[5], last_paset[5];
static int packet(u8 command, const u8 *data, size_t len) {
    packets++;
    /* Switching requires a masked TE. Ordinary wake does not. */
    if (in_transaction) {
        assert(d[0x70/4]&16);
        assert(!(d[0]&16)); /* panel commands follow the controller stop */
    }
    if (fail_packet && (packets==fail_packet || (fail_twice && packets>=fail_packet))) {failed++;return -EIO;}
    if (command==0xba) memcpy(last_scaler,data,len);
    if (command==0x2a) memcpy(last_caset,data,len);
    if (command==0x2b) memcpy(last_paset,data,len);
    return 0;
}
static int s9p_panel_dsim_write(struct s9p_panel *p,const u8 *data,size_t n) {
    return packet(data[0],data,n);
}
static int s9p_panel_dsim_write_header(struct s9p_panel *p,u8 t,u8 a,u8 b,bool c) {
    return packet(t,&a,1);
}
static int s9p_panel_dsim_write_long(struct s9p_panel *p,u8 t,const u8 *data,size_t n) {
    int ret=packet(t,data,0);
    if(!ret && t==MIPI_DSI_PICTURE_PARAMETER_SET) {assert(n==128);memcpy(last_pps,data,n);packet_seen=true;}
    return ret;
}
static int s9p_panel_dsim_write_offset(struct s9p_panel *p,u8 off,const u8 *data,size_t n) {
    return packet(data[0],data,n);
}
static void msleep(unsigned int ms) {now+=ms;}
static void usleep_range(unsigned int low,unsigned int high) {now+=low/1000;}
static s64 ktime_get(void) {return now;}
static s64 ktime_ms_delta(s64 a,s64 b) {return a-b;}
static void gpiod_set_value_cansleep(void *gpio,int value) {resets++;}
static int gpiod_get_value_cansleep(void *gpio) {return 1;}
static int s9p_panel_set_hs_clock(struct s9p_panel *p,bool on) {clocks++;return 0;}
static int s9p_panel_write_brightness_locked(struct s9p_panel *p,unsigned int value) {
    p->written_brightness=value;return 0;
}
static int s9p_panel_write_color_mode_locked(struct s9p_panel *p) {return 0;}
#define read_poll_timeout(op,value,cond,step,timeout,sleep,args...) ({ \
    value=op(args); (cond) ? 0 : -ETIMEDOUT; })
static u32 readl(void *p) {
    if(p==d+0x60/4 && shadow_read_hook) {
        void (*hook)(void)=shadow_read_hook;shadow_read_hook=NULL;hook();
    }
    uintptr_t a=(uintptr_t)p;
    if(a>=(uintptr_t)d && a<(uintptr_t)(d+ARRAY_SIZE(d))) {
        size_t offset=(u32*)p-d;
        if(offset>=0x4000/4 && offset<0x6000/4) assert((d[0x230/4]&255)==0xb1);
        if(offset==0 && (quiesce_fail || (lose_idle && latches && !instant_stops)))
            return d[0]&~32;
        if(offset==0 && busy_frame==latches && latches && stops==1) return d[0]&~32;
        if(offset==0x60/4 && drains_stuck) return 1u<<5;
    } else if(a>=(uintptr_t)g0 && a<(uintptr_t)(g0+ARRAY_SIZE(g0))) {
        assert((d[0x218/4]>>20&7)==5 && d[0x214/4]==(1u<<20));
        assert(p==g0 || p==g0+1 || p==g0+0x18/4);
        dpp_reads++;
        if(p==g0 && busy_dpp==latches && latches && stops==1) return g0[0]|4;
    } else assert((a>=(uintptr_t)i && a<(uintptr_t)(i+ARRAY_SIZE(i))) ||
                  (a>=(uintptr_t)s && a<(uintptr_t)(s+ARRAY_SIZE(s))));
    if(p==i && busy_frame==latches && latches && stops==1) return i[0]|4;
    return *(u32*)p;
}
static void writel(u32 v,void *p) {
    (void)readl(p);writes++;
    if(p==&d[0x4c/4]) {d[0x4c/4]&=~v;return;}
    if(p==&s[0x50/4]) {
        if(v&(1u<<24)) frame_clears++;
        s[0x50/4]&=~v;return;
    }
    if(reject_host_write && p==&s[0x38/4] && (v&0xffff)!=480) return;
    if(p==&g0[0x18/4]) {
        assert(!(d[0]&16) && (d[0x70/4]&17)==16);
        assert((v&~0x1fff1fffu)==(saved_g0[0x18/4]&~0x1fff1fffu));
        dpp_writes++;
        if(reject_dpp && dpp_writes==reject_dpp) return;
    }
    /* OUTFIFO size registers are not shadowed. A masked TE does not make
     * changing them on a running controller a stopped modeset.
     */
    if(p==&d[0x120/4] && v!=d[0x120/4] && (d[0]&16))
        geometry_while_running=true;
    if(p==&d[0]) v=(v&~0x30)|(d[0]&0x30); /* status bits are read-only */
    *(u32*)p=v;
    if(p==&d[0x60/4] && (v&(1u<<31))) {
        if(!(d[0]&1)) {
            stops++;
            if(!(d[0]&2)) instant_stops++;
            if((stop_fault && latches) ||
               (((stop_timeout && !starts) || (lose_idle && latches) || (g0[0]&4)) && (d[0]&2)))
                return;
            if(!(d[0]&2)) {i[0]&=~4;g0[0]&=~4;}
            d[0]=(d[0]&~16)|32;
            d[0x60/4]=0;
        } else {
            starts++;
            if(start_fault && starts==1) {d[0]&=~16;return;}
            d[0]|=16;
        }
    }
    if(p==&d[0x70/4] && (v&17)==1 && d[0x60/4]) {
        bool global = d[0x60/4] & (1u<<31);
        assert((d[0]&0x13)==0x13); /* enable, RUN_STATUS, then unmask TE */
        latches++;
        assert(packet_seen || i[0x10/4]==((2960u<<16)|1440));
        /* Samsung's normal submission rearms GLOBAL_CONTROL and requests a
         * global update, unlike the bootloader-only address handover. Model
         * that contract after a stopped FHD modeset. This is a candidate
         * mechanism, not a hardware measurement of the missing register.
         */
        bool reduced=i[0x10/4]!=((2960u<<16)|1440);
        if(reduced && latches>1) {
            followups++;
            if(!global || (fail_followup && followups==fail_followup)) return;
        }
        if(fail_latch && latches==1) return;
        d[0x60/4]=0;
        /* Reproduce test2's captured state: geometry latches while DECON's
         * observation interrupts are disabled and its pending register is zero.
         * DSIM records raw link completion independently of DECON's IRQs.
         */
        if(!(bad_frame && latches==1) &&
           !(reduced && bad_followup_frame && followups==bad_followup_frame)) {
            if((d[0x40/4]&0x2001)==0x2001 && !consume_decon_done)
                d[0x4c/4]|=1u<<13;
            if(!no_dsim_frame) s[0x50/4]|=1u<<24;
        }
        if(!(stuck_dma_shadow && latches==1)) memcpy(i+0x800/4,i,0x100);
        if(reduced && stale_followup_address && followups==stale_followup_address)
            i[0x840/4]=0xdead0000;
        if(reduced && stale_crop) i[0x818/4]=saved_i[0x818/4];
        if(flip_stale) i[0x840/4]=0xdead0000;
        if(frame_start_hook && irq_enabled) frame_start_hook();
        /* Test4 had fresh DSIM completion and the new DMA source, but
         * GLOBAL_CONTROL=0x113 and IDMA_OP_STATUS=4. Model a G0 size
         * mismatch as the cause, then require instant stop and rollback.
         */
        if((g0[0x18/4]&0x1fff1fff)!=i[0x18/4]) {
            d[0]&=~32;i[0]|=4;g0[0]|=4;mismatched_frame++;
            assert(d[0]==0x113 && i[0]==4 && (s[0x50/4]&(1u<<24)));
        }
    }
}
#define readl_poll_timeout(addr,value,cond,step,timeout) ({ \
    int result=-ETIMEDOUT; \
    for(int n=0;n<4;n++) {value=readl(addr);if(cond){result=0;break;}} result; })
'''
code += '\n'.join(re.findall(r'^#define EXYNOS9810_STAR_(?:GREENFIX|SLEEP|RESET|READY|START)[^\n]*',
                             header, re.MULTILINE)) + '\n'
code += keys
for sig in ['static int s9p_panel_disable_panel_key(', 'static int s9p_panel_write_dsc_locked(',
            'static int s9p_panel_write_window_locked(', 'static int s9p_panel_write_scaler_locked(',
            'bool s9p_panel_supports_dsu(', 'int s9p_panel_switch_mode(', 'int s9p_panel_set_mode_locked(',
            'static int s9p_panel_init_locked(',
            'static int s9p_panel_write_panel_locked(',
            'static int s9p_panel_write_sleep_locked(', 'static int s9p_panel_start_locked(',
            'static int s9p_panel_green_screen_recovery_locked(',
            'void s9p_panel_disable(', 'void s9p_panel_wake(', 'void s9p_panel_enable(']:
    code += function('s9p-panel.c', sig)
code += host
code += r'''
struct drm_framebuffer {int refs; unsigned int width,height,pitches[1],offsets[1]; void *obj[1];};
struct drm_plane_state {struct drm_framebuffer *fb; unsigned int src_x,src_y;};
struct drm_display_mode {
    int hdisplay,hsync_start,hsync_end,htotal;
    int vdisplay,vsync_start,vsync_end,vtotal,clock,flags,type;
};
enum drm_mode_status {MODE_OK, MODE_BAD};
struct drm_crtc_commit {int hw_done,flip_done;};
struct drm_crtc_state {
    struct drm_display_mode mode;
    struct drm_crtc_commit *commit;
    bool active;
    void *event;
};
struct drm_pending_vblank_event {int unused;};
struct drm_device {struct device *dev;int event_lock;};
struct drm_crtc {struct drm_crtc_state *state;struct drm_device *dev;};
struct drm_simple_display_pipe {
    struct drm_crtc crtc;
    struct {struct drm_plane_state *state;} plane;
};
struct drm_connector {
    void *dev;
    struct {int width_mm,height_mm;} display_info;
};
struct s9p_decon {
    struct drm_simple_display_pipe pipe;
    struct drm_connector connector;
    struct drm_device drm;
    void *decon,*dma_regs,*dsim;
    dma_addr_t black_dma;
    struct s9p_panel *panel;
    unsigned int width,height,win,chan,preferred_width;
    struct s9p_dsu dsu;
    bool command_mode,hw_trigger,enabled,restore_failed,flip_failed;
    struct drm_pending_vblank_event *flip_event;
    uint64_t flip_cookie;
    u32 flip_address;
    bool flip_vblank_ref;
    struct drm_framebuffer *retained_fb,*retained_next_fb;
    int irq_frame_start;
};
#define to_s9p_decon(d) container_of(d,struct s9p_decon,drm)
static struct drm_display_mode reported[3];
static int reported_count;
#define DRM_MODE_TYPE_DRIVER 1
#define DRM_MODE_TYPE_PREFERRED 2
#define DIV_ROUND_CLOSEST(n,d) (((n)+(d)/2)/(d))
static struct drm_display_mode *drm_mode_create(void *dev) {
    assert(reported_count<3);
    reported[reported_count]=(struct drm_display_mode){0};return &reported[reported_count];
}
static bool drm_mode_equal(const struct drm_display_mode *a,const struct drm_display_mode *b) {
    return !memcmp(a,b,offsetof(struct drm_display_mode,type));
}
static void drm_mode_set_name(struct drm_display_mode *m) {}
static void drm_mode_probed_add(struct drm_connector *c,struct drm_display_mode *m) {
    assert(m==&reported[reported_count]);reported_count++;
}
#define readl_relaxed readl
#define writel_relaxed writel
#define DECON_SHADOW_REG_UPDATE_REQ 0x60
#define DECON_SHADOW_REQ_GLOBAL BIT(31)
#define DECON_SHADOW_REQ_WIN(w) BIT(w)
#define DECON_HW_SW_TRIG_CONTROL 0x70
#define DECON_HW_TRIG_EN BIT(0)
#define DECON_HW_TRIG_MASK_DECON BIT(4)
#define IDMA_IN_BASE_ADDR_Y 0x40
#define IDMA_SHD_BANK 0x800
#define DECON_INTERRUPT_PENDING 0x4c
#define DECON_EXTRA_INTERRUPT_PENDING 0x50
#define DECON_FRAME_START_INT_PEND BIT(12)
#define DECON_FRAME_DONE_INT_PEND BIT(13)
#define DECON_EXTRA_INT_PEND BIT(4)
typedef int irqreturn_t;
#define IRQ_HANDLED 1
#define SHADOW_POLL_US 250
#define SHADOW_TIMEOUT_US 50000
static void *s9p_chan_regs(const struct s9p_decon *p,unsigned int ch) {
    return p->dma_regs;
}
struct platform_device {struct device dev;};
static unsigned int s9p_resolution;
static int no_dpp_resource, mapped;
#define IS_ERR(p) ((p)==NULL)
#define PTR_ERR(p) (-(long)ENODEV)
static void *devm_platform_ioremap_resource(struct platform_device *pdev,unsigned int n) {
    assert(n==2);mapped++;return no_dpp_resource?NULL:g0;
}
struct drm_gem_dma_object {dma_addr_t dma_addr;};
#define to_drm_gem_dma_obj(obj) ((struct drm_gem_dma_object *)(obj))
static void s9p_panel_up(struct s9p_decon *p) {s9p_panel_wake(p->panel);}
static bool s9p_panel_sleep;
static void s9p_panel_down(struct s9p_decon *p) {s9p_panel_disable(p->panel,s9p_panel_sleep);}
static bool s9p_panel_dcs_enabled(void) {return true;}
static void s9p_frame_start_irq_set(struct s9p_decon *p,bool on) {irq_enabled=on;}
static void drm_crtc_vblank_on(struct drm_crtc *crtc) {vblank_enabled++;}
static void drm_crtc_vblank_off(struct drm_crtc *crtc) {vblank_enabled--;}
static int delivered, vblank_refs, vblank_error, error_logs, frame_sequence;
static int last_event_sequence;
static void (*vblank_hook)(void);
static void (*event_sent_hook)(void);
#define drm_framebuffer_get(fb) ((fb)->refs++)
#define drm_framebuffer_put(fb) assert((fb)->refs-- > 0)
static void drm_crtc_handle_vblank(struct drm_crtc *crtc) {
    assert(!crtc->dev->event_lock); frame_sequence++;
    if(vblank_hook) vblank_hook();
}
static void drm_crtc_send_vblank_event(struct drm_crtc *crtc,void *event) {
    assert(event && crtc->dev->event_lock);delivered++;last_event_sequence=frame_sequence;
    if(event_sent_hook) event_sent_hook();
}
static int drm_crtc_vblank_get(struct drm_crtc *crtc) {
    if(vblank_error) return -EINVAL;
    vblank_refs++;return 0;
}
#define drm_crtc_vblank_put(crtc) assert(vblank_refs-- > 0)
static void drm_crtc_arm_vblank_event(struct drm_crtc *crtc,void *event) {
    drm_crtc_send_vblank_event(crtc,event);drm_crtc_vblank_put(crtc);
}
#define spin_lock_irqsave(lock,flags) do { (flags)=1; assert((*(lock))++==0); } while(0)
#define spin_unlock_irqrestore(lock,flags) do { assert(flags && (*(lock))--==1); } while(0)
#define drm_err(...) (error_logs++)
#define drm_err_ratelimited(...) (error_logs++)
'''
for signature in ['static u32 s9p_shadow_mask(', 'static u32 s9p_active_address(', 'static void s9p_complete_flip(',
                  'static irqreturn_t s9p_decon_irq(', 'static int s9p_wait_shadow_idle(',
                  'static void s9p_hw_trigger_unmask(',
                  'static void s9p_decon_program_address(',
                  'static void s9p_decon_pipe_enable(', 'static void s9p_decon_blank(',
                  'static void s9p_decon_pipe_disable(', 'static void s9p_decon_pipe_update(',
                  'static void s9p_decon_fill_mode(', 'static enum drm_mode_status s9p_decon_mode_valid(']:
    code += function('s9p-decon.c', signature)
code += function('s9p-decon.c', 'static int s9p_decon_pipe_check(')
code += function('s9p-decon.c', 'static int s9p_decon_get_modes(')
code += function('s9p-decon.c', 'static int s9p_decon_select_mode(')
code += r'''
struct work_struct {void (*fn)(struct work_struct *);};
struct drm_atomic_commit {
    struct work_struct commit_work;
    struct drm_device *dev;
    struct drm_crtc_state *old,*next;
    struct drm_plane_state *plane;
    int prepared,swapped,refs,fenced,finished,ordinary,error;
};
#define completion_done(flag) (*(flag))
#define WARN_ON(cond) (cond)
#define drm_atomic_get_old_crtc_state(s,c) ((void)(c),(s)->old)
#define drm_atomic_get_new_crtc_state(s,c) ((void)(c),(s)->next)
#define drm_atomic_crtc_needs_modeset(s) ((s)->active)
#define drm_atomic_helper_commit(d,s,n) ((s)->ordinary++,0)
#define drm_atomic_helper_setup_commit(s,n) ((s)->error==1?-ENOMEM:0)
#define drm_atomic_helper_prepare_planes(d,s) ((s)->error==2?-ENOMEM:((s)->prepared++,0))
#define drm_atomic_helper_unprepare_planes(d,s) ((s)->prepared--)
#define drm_atomic_helper_wait_for_fences(d,s,pre) ((s)->error==3?-EINTR:((s)->fenced++,0))
#define drm_atomic_helper_wait_for_dependencies(s) assert((s)->swapped)
#define drm_atomic_helper_commit_cleanup_done(s) ((s)->finished++)
#define drm_atomic_commit_get(s) ((s)->refs++)
#define drm_atomic_commit_put(s) ((s)->refs--)
#define drm_crtc_commit_wait(c) ((c) && (!(c)->hw_done || !(c)->flip_done)?-ETIMEDOUT:0)
#define INIT_WORK(w,f) ((w)->fn=(f))
static struct work_struct *pending;
#define queue_work(q,w) (pending=(w))
static int drm_atomic_helper_swap_state(struct drm_atomic_commit *a,bool stall) {
    struct s9p_decon *p=to_s9p_decon(a->dev);
    assert(!stall && a->prepared && !a->swapped);
    assert(i[0x840/4]==p->black_dma && i[0x818/4]==SIZE(a->next->mode.hdisplay,a->next->mode.vdisplay));
    p->pipe.crtc.state=a->next;p->pipe.plane.state=a->plane;a->swapped++;
    return 0;
}
static void s9p_decon_commit_tail(struct drm_atomic_commit *a) {
    struct s9p_decon *p=to_s9p_decon(a->dev);
    assert(a->fenced && a->refs==1 && a->prepared && a->swapped);
    if(a->old->active) s9p_decon_pipe_disable(&p->pipe);
    s9p_decon_pipe_update(&p->pipe,NULL);
    assert(a->next->event && i[0x840/4]==p->black_dma);
    s9p_decon_pipe_enable(&p->pipe,a->next,a->plane);
    assert(!a->next->event && p->enabled);
    a->prepared--;
}
'''
code += function('s9p-decon.c', 'static void s9p_decon_modeset_tail(')
code += function('s9p-decon.c', 'static int s9p_decon_atomic_commit(')
code += r'''
static struct s9p_decon *irq_target;
static void simulate_frame_start(void) {
    d[0x4c/4] |= DECON_FRAME_START_INT_PEND;
    s9p_decon_irq(0,irq_target);
}
static struct device dev;
static struct s9p_panel panel;
static struct s9p_dsu dsu={.dev=&dev,.decon=d,.dsim=s,.idma=i,.dpp=g0,.win=5};
static const struct s9p_dsu_mode *mode;
static int call(void) {
    in_transaction=true;
    int ret=s9p_panel_switch_mode(&panel,&dsu,NULL,mode,0xa0000000);
    assert(!panel.lock);
    in_transaction=false;return ret;
}
static void reset(void) {
    memset(d,0,sizeof(d));memset(i,0,sizeof(i));memset(s,0,sizeof(s));
    panel=(struct s9p_panel){.panel_id=0x911443,.mode=&s9p_native_mode};
    dpp_reads=dpp_writes=reject_dpp=busy_dpp=stale_crop=mismatched_frame=0;
    mapped=no_dpp_resource=0;
    delivered=vblank_refs=vblank_error=error_logs=frame_sequence=last_event_sequence=0;
    frame_start_hook=shadow_read_hook=NULL;vblank_hook=event_sent_hook=NULL;irq_target=NULL;flip_stale=0;
    pending=NULL;s9p_panel_sleep=false;
    memset(g0,0,sizeof(g0));g0[0x18/4]=SIZE(1440,2960)|0x80008000;
    memcpy(saved_g0,g0,sizeof(g0));
    writes=packets=failed=latches=0;packet_seen=false;
    geometry_while_running=false;
    stops=starts=instant_stops=stop_timeout=stop_fault=start_fault=0;
    stuck_dma_shadow=0;
    frame_clears=no_dsim_frame=consume_decon_done=0;
    fail_followup=followups=irq_enabled=vblank_enabled=0;
    bad_followup_frame=stale_followup_address=busy_frame=0;
    resets=clocks=0;now=0;in_transaction=false;
    fail_packet=fail_twice=fail_latch=bad_frame=reject_host_write=0;
    quiesce_fail=drains_stuck=lose_idle=0;
    d[0]=0x133;d[0x70/4]=0x1001;d[0x230/4]=0xb1;d[0x214/4]=1u<<20;
    d[0x218/4]=5u<<20;
    d[0xa0/4]=SIZE(1440,2960);d[0x120/4]=SIZE(240,2960);
    d[0x124/4]=240;d[0x128/4]=SIZE(240,40);d[0x200/4]=SIZE(1440,2960);
    d[WIN_END(5)/4]=SIZE(1439,2959);
    i[0x10/4]=i[0x18/4]=SIZE(1440,2960);i[0x40/4]=i[0x44/4]=0xcc000000;
    i[0x08/4]=0x02000000;i[0x810/4]=i[0x10/4];
    s[0x30/4]=2960;s[0x34/4]=0xea0;s[0x38/4]=480;s[0x3c/4]=SIZE(480,2960);
    s[0x74/4]=10;s[0x78/4]=SIZE(720,720);
    s[0x50/4]=0x33100000; /* test2 left a possibly stale DSIM frame-done flag */
    memcpy(i+0x800/4,i,0x100);
    for(int enc=0x4000;enc<=0x5000;enc+=0x1000) {
        d[enc/4]=0x228;d[(enc+0xc)/4]=0x30f0;
        d[(enc+0x24)/4]=0x30800b90;d[(enc+0x28)/4]=SIZE(40,720);
        d[(enc+0x2c)/4]=SIZE(720,720);d[(enc+0x30)/4]=0x020001b4;
        d[(enc+0x34)/4]=0x0020046c;d[(enc+0x38)/4]=0x000a000c;
        d[(enc+0x3c)/4]=0x027701e9;d[(enc+0x40)/4]=0x180010f0;
    }
    memcpy(saved_d,d,sizeof(d));memcpy(saved_i,i,sizeof(i));memcpy(saved_s,s,sizeof(s));
}
static void native(void) {
    assert(panel.mode==&s9p_native_mode && d[0x70/4]==saved_d[0x70/4]);
    assert(!memcmp(g0,saved_g0,sizeof(g0)));
    for(size_t n=0;n<ARRAY_SIZE(d);n++) if(n!=0x4c/4) assert(d[n]==saved_d[n]);
    assert(!memcmp(i,saved_i,sizeof(i)));
    for(size_t n=0;n<ARRAY_SIZE(s);n++) if(n!=0x50/4) assert(s[n]==saved_s[n]);
}
static void check_panel(bool reduced) {
    const struct s9p_dsu_mode *expected=reduced?mode:&s9p_native_mode;
    u32 w=expected->width,h=expected->height;
    assert(panel.mode==expected && packet_seen);
    assert(last_scaler[0]==0xba && last_scaler[1]==(w==1440?1:w==1080?2:0));
    assert(!memcmp(last_scaler+2,"\x26\x08\x08\xf3",4));
    assert(last_caset[0]==0x2a && !last_caset[1] && !last_caset[2]);
    assert(last_paset[0]==0x2b && !last_paset[1] && !last_paset[2]);
    assert(last_caset[3]*256u+last_caset[4]==w-1);
    assert(last_paset[3]*256u+last_paset[4]==h-1);
    printf("%u ",w);
    for(size_t n=0;n<sizeof(last_pps);n++) printf("%02x",last_pps[n]);
    puts("");
}
static void wake_cycle(bool reduced) {
    int old_resets=resets,old_clocks=clocks;
    panel.reset=panel.ready=(void*)1;panel.panel_greenfix=true;panel.panel_enabled=true;
    panel.panel_brightness=380;
    s9p_panel_disable(&panel,true);
    assert(panel.asleep && !panel.panel_enabled);
    packet_seen=false;memset(last_scaler,0,sizeof(last_scaler));
    memset(last_caset,0,sizeof(last_caset));memset(last_paset,0,sizeof(last_paset));
    now+=5000;
    s9p_panel_wake(&panel);assert(!panel.asleep);
    s9p_panel_enable(&panel);
    assert(panel.panel_enabled && panel.written_brightness==380);
    assert(resets==old_resets+2 && clocks==old_clocks+2);
    check_panel(reduced);
}
static void check_framebuffer(void) {
    u32 w=mode->width,h=mode->height;
    struct s9p_decon priv={.width=1440,.height=2960,.preferred_width=720};
    struct drm_gem_dma_object obj={.dma_addr=0xa2000000};
    struct drm_framebuffer fb={.width=w,.height=h,.pitches={w*4},.obj={&obj}};
    struct drm_plane_state state={.fb=&fb};
    struct drm_crtc_state crtc={0};
    int before=writes;
    s9p_decon_fill_mode(&crtc.mode,mode);
    assert(!s9p_decon_pipe_check(&priv.pipe,&state,&crtc));
    fb.pitches[0]+=32;assert(!s9p_decon_pipe_check(&priv.pipe,&state,&crtc));
    fb.pitches[0]++;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    fb.pitches[0]=w*4-4;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    fb.pitches[0]=65536*4;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    fb.pitches[0]=w*4;fb.offsets[0]=4;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    fb.offsets[0]=0;fb.width=w-8;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    fb.width=w;fb.height=h+1;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    fb.height=h;state.src_x=1;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    state.src_x=0;state.src_y=1;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    state.src_y=0;
    obj.dma_addr=0;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    obj.dma_addr=1ull<<32;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    obj.dma_addr=0xfffff000;assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    obj.dma_addr=0xa2000000;crtc.mode.clock++;
    assert(s9p_decon_pipe_check(&priv.pipe,&state,&crtc)==-EINVAL);
    assert(writes==before && priv.width==1440);
}
static void check_modes(struct s9p_decon *p) {
    const int widths[]={720,1080,1440},heights[]={1480,2220,2960},clocks_khz[]={65296,145893,258458};
    int count=p->preferred_width?3:1;
    reported_count=0;
    assert(s9p_decon_get_modes(&p->connector)==count && reported_count==count);
    for(int n=0;n<count;n++) {
        struct drm_display_mode m=reported[n];
        int idx=count==1?2:n;
        assert(m.hdisplay==widths[idx] && m.vdisplay==heights[idx] && m.clock==clocks_khz[idx]);
        assert(m.htotal==m.hdisplay+6 && m.vtotal==m.vdisplay+19);
        assert(m.type==(DRM_MODE_TYPE_DRIVER|((count==1 || widths[idx]==p->preferred_width)?DRM_MODE_TYPE_PREFERRED:0)));
        assert(s9p_decon_mode_valid(&p->pipe,&m)==MODE_OK);
        m.vdisplay++;assert(s9p_decon_mode_valid(&p->pipe,&m)==MODE_BAD);
        m=reported[n];m.flags=1;assert(s9p_decon_mode_valid(&p->pipe,&m)==MODE_BAD);
        m=reported[n];m.htotal++;assert(s9p_decon_mode_valid(&p->pipe,&m)==MODE_BAD);
        m=reported[n];m.hdisplay=1072;assert(s9p_decon_mode_valid(&p->pipe,&m)==MODE_BAD);
    }
    struct drm_display_mode hd={0};
    s9p_decon_fill_mode(&hd,s9p_dsu_find_mode(720));
    assert(s9p_decon_mode_valid(&p->pipe,&hd)==(count==1?MODE_BAD:MODE_OK));
}
static void check_pipe_handoff(void) {
    struct platform_device pdev={0};
    struct s9p_decon p={.decon=d,.dma_regs=i,.dsim=s,.panel=&panel,.win=5,
        .width=1440,.height=2960,.command_mode=true,.hw_trigger=true,.black_dma=0xa0000000};
    reset();s9p_resolution=1440;
    assert(!s9p_decon_select_mode(&pdev,&p) && !mapped && !writes);native();
    check_modes(&p);
    s9p_resolution=900;
    assert(!s9p_decon_select_mode(&pdev,&p) && !mapped && !writes);native();
    s9p_resolution=mode->width;p.chan=1;
    assert(!s9p_decon_select_mode(&pdev,&p) && !mapped && !writes);native();
    p.chan=0;no_dpp_resource=1;
    assert(!s9p_decon_select_mode(&pdev,&p) && mapped==1 && !writes);native();
    reset();reject_dpp=1;
    assert(!s9p_decon_select_mode(&pdev,&p) && p.width==1440 && p.height==2960);native();
    check_modes(&p);
    assert(mismatched_frame==1 && instant_stops==1 && dpp_writes==2 && latches==2);
    reset();assert(!s9p_decon_select_mode(&pdev,&p) && mapped==1 && latches==3);
    assert(p.width==mode->width && p.height==mode->height && p.preferred_width==p.width);
    check_modes(&p);
    struct drm_gem_dma_object object={.dma_addr=0xa1000000};
    struct drm_framebuffer fb={.obj={&object},.pitches={p.width*4}};
    struct drm_plane_state plane={.fb=&fb};
    struct drm_crtc_state crtc={0};
    panel.panel_enabled=true; /* panel_create() already enabled it at probe */
    s9p_decon_pipe_enable(&p.pipe,&crtc,&plane);
    assert(!s9p_wait_shadow_idle(&p));
    assert(i[0x840/4]==object.dma_addr && p.enabled && irq_enabled && vblank_enabled==1);
    for(int n=0;n<3;n++) {
        object.dma_addr+=0x100000;
        d[0]&=~1; /* normal FHD submission must rearm per-frame enable */
        s9p_decon_program_address(&p,object.dma_addr,p.width*4);
        assert(!s9p_wait_shadow_idle(&p) && i[0x840/4]==object.dma_addr);
        assert(i[0x810/4]==SIZE(p.width,p.height) && dpp_writes==1);
    }
    d[0x60/4]=1u<<31;
    assert(s9p_wait_shadow_idle(&p)==-ETIMEDOUT);
    /* Native address-only handover must not stop/restart the controller. */
    reset();p.width=1440;p.height=2960;p.preferred_width=0;
    s9p_decon_program_address(&p,0xa1000000,5760);
    assert(!s9p_wait_shadow_idle(&p) && !starts && !stops && !dpp_reads);
    assert(i[0x840/4]==0xa1000000 && i[0x810/4]==SIZE(1440,2960));
    d[0x60/4]=1u<<31;assert(!s9p_wait_shadow_idle(&p));
}
static void test_mode(u32 w,u32 h,u32 sh) {
    u32 slice=w/2,fifo=w/6;
    mode=s9p_dsu_find_mode(w);
    assert(mode && mode->width==w && mode->height==h && mode->slice_height==sh);
    reset();assert(call()==1);assert(panel.mode==mode && latches==3 && followups==2);check_panel(true);
    assert(!geometry_while_running);
    assert(!d[0x40/4] && !d[0x4c/4] && frame_clears==3);
    assert((s[0x50/4]&~(1u<<24))==(saved_s[0x50/4]&~(1u<<24)));
    assert(stops==1 && starts==3 && !instant_stops);
    assert(i[0x10/4]==SIZE(w,h) && i[0x18/4]==i[0x10/4]);
    assert(g0[0x18/4]==(SIZE(w,h)|0x80008000) && dpp_writes==1 && !mismatched_frame);
    assert(i[0x40/4]==0xa0000000 && i[0x44/4]==0xa0000000);
    assert(d[0xa0/4]==SIZE(w,h) && d[0x200/4]==SIZE(w,h) && d[WIN_END(5)/4]==SIZE(w-1,h-1));
    assert(d[0x120/4]==SIZE(fifo,h) && d[0x124/4]==fifo && d[0x128/4]==SIZE(fifo,sh));
    assert(s[0x30/4]==h && s[0x34/4]==(w==720?0x1b77:0x14ef) && s[0x38/4]==w/3);
    assert(s[0x3c/4]==SIZE(w/3,h) && s[0x78/4]==SIZE(slice,slice));
    for(int enc=0x4000;enc<=0x5000;enc+=0x1000) {
        assert(d[enc/4]==0x228 && d[(enc+0xc)/4]==(0x3000|fifo));
        assert(d[(enc+0x24)/4]==(0x30800000|h) && d[(enc+0x28)/4]==SIZE(sh,slice));
        assert(d[(enc+0x2c)/4]==SIZE(slice,slice) && d[(enc+0x30)/4]==0x020001b4);
        assert(d[(enc+0x34)/4]==(w==720?0x002005ba:0x002002e3));
        assert(d[(enc+0x38)/4]==(w==720?0x0005000c:0x0007000c));
        assert(d[(enc+0x3c)/4]==(w==720?0x01510210:0x03500364));
        assert(d[(enc+0x40)/4]==0x180010f0);
    }
    int switch_packets=packets;
    wake_cycle(true);wake_cycle(true);
    reset();mutex_lock(&panel.lock);
    assert(!s9p_panel_set_mode_locked(&panel,&s9p_native_mode));
    mutex_unlock(&panel.lock);check_panel(false);
    wake_cycle(false);wake_cycle(false);
    check_framebuffer();
    check_pipe_handoff();
    reset();panel.panel_id=0;assert(!call() && !writes && !packets);
    reset();panel.panel_id=0x911453;assert(call()==1);
    reset();s[0x50/4]&=~(1u<<24);assert(call()==1 && frame_clears==3);
    reset();d[0x40/4]=0x2001;consume_decon_done=1;assert(call()==1 && !d[0x4c/4]);
    reset();d[0x70/4]=0x1281;assert(call()==1 && d[0x70/4]==0x1281);
    reset();assert(s9p_dsu_queue_frame(&dev,d,i,6,0xa0000000,SIZE(w,h))==-EINVAL && !writes);
    assert(s9p_dsu_queue_frame(&dev,d,i,5,0,SIZE(w,h))==-EINVAL && !writes);
    assert(s9p_dsu_queue_frame(&dev,d,i,5,1ull<<32,SIZE(w,h))==-EINVAL && !writes);
    assert(!s9p_panel_switch_mode(&panel,&dsu,NULL,mode,0xffffffe0ull) && !writes);
    reset();d[0]&=~1;assert(!call() && !writes && !packets);
    reset();panel.asleep=true;assert(!call() && !packets && !writes);
    reset();d[0x230/4]=0;assert(!call() && !writes && !packets);
    reset();d[0x218/4]=0;assert(!call() && !writes && !dpp_reads);
    reset();i[0x840/4]=0;assert(!call() && !writes && !dpp_reads);
    reset();i[0x818/4]^=1;assert(!call() && !writes && !dpp_reads);
    reset();g0[0x18/4]^=1;assert(!call() && !dpp_writes && !packets && !stops);
    reset();g0[0]=4;assert(!call() && !dpp_writes && !packets && !stops);
    reset();quiesce_fail=1;assert(!call() && !packets);native();
    reset();drains_stuck=1;assert(!call() && !writes && !packets);
    reset();d[0x128/4]^=1;memcpy(saved_d,d,sizeof(d));assert(!call() && !packets);native();
    for(int n=1;n<=switch_packets;n++) {
        reset();fail_packet=n;assert(!call());native();check_panel(false);assert(failed==1);
    }
    reset();fail_latch=1;assert(!call() && latches==2);native();check_panel(false);
    reset();bad_frame=1;assert(!call() && latches==2 && frame_clears==2);native();
    reset();d[0x40/4]=0x2001;no_dsim_frame=1;
    assert(call()<0 && (d[0x4c/4]&(1u<<13)) && frame_clears==2);
    assert((d[0x70/4]&17)==16 && !(s[0x50/4]&(1u<<24)));
    reset();stuck_dma_shadow=1;assert(!call() && latches==2);native();
    reset();stale_crop=1;assert(!call() && latches==2);native();
    for(int n=1;n<=2;n++) {
        reset();fail_followup=n;assert(!call() && followups==n);native();
        reset();bad_followup_frame=n;assert(!call() && followups==n);native();
        reset();stale_followup_address=n;assert(!call() && followups==n);native();
    }
    for(int n=1;n<=3;n++) {
        reset();busy_frame=n;assert(!call());native();
        reset();busy_dpp=n;assert(!call() && latches==n+1);native();
    }
    reset();reject_host_write=1;assert(!call());native();
    reset();stop_timeout=1;assert(call()==1 && instant_stops==1 && !geometry_while_running);
    reset();start_fault=1;assert(!call());native();
    reset();fail_latch=lose_idle=1;assert(!call() && instant_stops==1);native();
    reset();fail_packet=fail_twice=1;assert(call()<0 && (d[0x70/4]&17)==16);
    reset();fail_latch=stop_fault=1;assert(call()<0 && (d[0x70/4]&17)==16);
}
static void test_runtime(bool nonblock) {
    /* Traverse every directed edge twice, once directly and once after
     * blanking. Use a pair of primary buffers with different padded pitches.
     */
    const int path[]={720,1080,1440,720,1440,1080,720};
    struct platform_device pdev={0};
    struct s9p_decon p={.decon=d,.dma_regs=i,.dsim=s,.panel=&panel,.win=5,
        .width=1440,.height=2960,.command_mode=true,.hw_trigger=true,.black_dma=0xa0000000};
    struct drm_gem_dma_object obj[2]={{.dma_addr=0xb0000000},{.dma_addr=0xb2000000}};
    struct drm_framebuffer fb[2];
    struct drm_plane_state plane[2]={{.fb=fb},{.fb=fb+1}};
    struct drm_crtc_commit commit={.hw_done=1,.flip_done=1};
    struct drm_crtc_state crtc[2]={0};
    reset();s9p_resolution=720;s[0x34/4]=0x12340ea1;
    assert(!s9p_decon_select_mode(&pdev,&p) && p.preferred_width==720);
    assert(p.dsu.native_underrun==0xea1);
    p.pipe.crtc.dev=&p.drm;irq_target=&p;frame_start_hook=simulate_frame_start;
    for(int n=0;n<=12;n++) {
        int cur=n%2,prev=1-cur;
        struct drm_crtc_state *next=&crtc[cur],*old=&crtc[prev];
        const struct s9p_dsu_mode *target=s9p_dsu_find_mode(path[n?1+(n-1)%6:0]);
        u32 w=target->width,h=target->height,stride=w+(cur?8:16);
        *next=(struct drm_crtc_state){.active=true,.commit=&commit,.event=&p};
        s9p_decon_fill_mode(&next->mode,target);
        fb[cur]=(struct drm_framebuffer){.width=w,.height=h,.pitches={stride*4},.obj={obj+cur}};
        struct drm_atomic_commit a={.dev=&p.drm,.old=old,.next=next,.plane=plane+cur};
        int before=writes,events=delivered;
        check_modes(&p);
        assert(!s9p_decon_pipe_check(&p.pipe,a.plane,next) && writes==before);
        if(!n) {
            assert(!s9p_decon_atomic_commit(&p.drm,&a,nonblock) && a.ordinary && writes==before);
            p.pipe.crtc.state=next;p.pipe.plane.state=a.plane;
            s9p_decon_pipe_enable(&p.pipe,next,a.plane);
        } else {
            if(n>6) {
                old->active=false;s9p_panel_sleep=(n%2)==0;
                s9p_decon_pipe_disable(&p.pipe);
                assert(!p.enabled && !vblank_enabled && i[0x840/4]==p.black_dma);
                assert(!panel.panel_enabled && panel.asleep==s9p_panel_sleep);
                now+=5000;
            }
            if(n==1) {
                commit.flip_done=0;
                assert(s9p_decon_atomic_commit(&p.drm,&a,true)==-EBUSY);
                assert(s9p_decon_atomic_commit(&p.drm,&a,false)==-EIO);
                commit.flip_done=1;
                for(int err=1;err<=3;err++) {
                    a.error=err;
                    assert(s9p_decon_atomic_commit(&p.drm,&a,false)==(err==3?-EINTR:-ENOMEM));
                    assert(!a.prepared && !a.swapped && writes==before);
                }
                a.error=0;
                /* Even internally consistent DMA banks cannot be restored
                 * if the address or stride differs from the pinned primary.
                 */
                for(int reg=0x10;reg<=0x40;reg+=0x30) {
                    i[reg/4]^=64;i[(reg+0x800)/4]^=64;
                    assert(s9p_decon_atomic_commit(&p.drm,&a,nonblock)==-EIO);
                    assert(!a.prepared && !a.swapped && writes==before);
                    i[reg/4]^=64;i[(reg+0x800)/4]^=64;
                }
            }
            u32 old_addr=i[0x840/4],old_source=i[0x810/4],old_size=i[0x818/4];
            u32 old_underrun=s[0x34/4];
            /* A bad DPP latch or panel command must fail the ioctl and leave
             * the previous data, event and KMS state in place for a retry.
             */
            if(n%2 && n<=6) fail_packet=packets+2;
            else reject_dpp=dpp_writes+1;
            assert(s9p_decon_atomic_commit(&p.drm,&a,nonblock)==-EIO);
            assert(!a.prepared && !a.swapped && !a.refs && !pending && !a.ordinary);
            assert(!p.restore_failed && panel.mode==mode && p.width==mode->width);
            assert(p.pipe.crtc.state==old && p.pipe.plane.state==plane+prev && next->event);
            assert(i[0x840/4]==old_addr && i[0x810/4]==old_source && i[0x818/4]==old_size);
            assert(s[0x34/4]==old_underrun && (g0[0x18/4]&DPP_SIZE_MASK)==old_size);
            assert(delivered==events && panel.panel_enabled==old->active);
            assert(panel.asleep==(!old->active && s9p_panel_sleep));
            reject_dpp=fail_packet=0;a.fenced=0;
            int frames=frame_clears;
            assert(!s9p_decon_atomic_commit(&p.drm,&a,nonblock));
            assert(a.swapped && frame_clears==frames+3);
            if(nonblock) {
                assert(pending==&a.commit_work && a.refs==1 && !a.fenced && !a.finished);
                assert(delivered==events && i[0x840/4]==p.black_dma);
                pending->fn(pending);pending=NULL;
            }
            assert(!a.prepared && !a.refs && a.finished==1);
        }
        mode=target;
        assert(!geometry_while_running && p.enabled && irq_enabled && vblank_enabled==1);
        assert(p.width==w && p.height==h && p.preferred_width==720 && delivered==events+1);
        assert(i[0x840/4]==obj[cur].dma_addr && i[0x810/4]==SIZE(stride,h));
        assert(i[0x818/4]==SIZE(w,h) && d[0xa0/4]==SIZE(w,h));
        assert(g0[0x18/4]==(SIZE(w,h)|0x80008000) && panel.panel_enabled);
        assert(s[0x34/4]==(0x12340000|(w==1440?0xea1:mode->underrun)));
        assert(s[0x3c/4]==SIZE(w/3,h) && d[0x128/4]==SIZE(w/6,mode->slice_height));
        for(int enc=DSC0;enc<=DSC1;enc+=0x1000)
            assert(d[(enc+0x28)/4]==SIZE(mode->slice_height,w/2));
        check_panel(true);wake_cycle(true);
        next->event=&p;fb[cur].pitches[0]+=64;obj[cur].dma_addr+=0x10000;
        s9p_decon_pipe_update(&p.pipe,NULL);
        assert(i[0x840/4]==obj[cur].dma_addr && i[0x810/4]==SIZE(stride+16,h));
        assert(!next->event && delivered==events+2 && i[0x818/4]==SIZE(w,h));
        simulate_frame_start();assert(delivered==events+2 && !vblank_refs);
    }
    /* Do not accept more flips if the old panel mode cannot be restored. */
    struct drm_atomic_commit a={.dev=&p.drm,.old=crtc,.next=crtc+1,.plane=plane+1};
    a.next->active=true;a.next->event=&p;
    fail_packet=packets+1;fail_twice=1;
    assert(s9p_decon_atomic_commit(&p.drm,&a,nonblock)==-EIO && p.restore_failed);
    assert(!a.swapped && !a.prepared && (d[0x70/4]&17)==16);
    int before=writes;
    assert(s9p_decon_atomic_commit(&p.drm,&a,false)==-EIO && writes==before);
}

static struct drm_crtc_state queued_crtc;
static void swap_next_state(void) {
    event_sent_hook=NULL;
    irq_target->pipe.crtc.state=&queued_crtc;
}
static void replace_during_vblank(void) {
    vblank_hook=NULL;
    /* The old snapshot may already be complete or may have no event. */
    irq_target->flip_cookie++;
    irq_target->flip_event=(void *)2;
    irq_target->flip_address=i[0x840/4];
}
static void test_flip_completion(unsigned int width) {
    for(int fault=0;fault<9;fault++) {
        reset();s9p_resolution=width;
        struct platform_device pdev={0};
        struct s9p_decon p={.decon=d,.dma_regs=i,.dsim=s,.panel=&panel,.win=5,
            .width=1440,.height=2960,.command_mode=true,.hw_trigger=true,.black_dma=0xa0000000};
        assert(!s9p_decon_select_mode(&pdev,&p));
        const struct s9p_dsu_mode *profile=s9p_dsu_find_mode(width);
        struct drm_gem_dma_object obj[2]={{.dma_addr=0xb0000000},{.dma_addr=0xb2000000}};
        struct drm_framebuffer fb[2]={
            {.width=width,.height=profile->height,.pitches={width*4},.obj={obj}},
            {.width=width,.height=profile->height,.pitches={width*4},.obj={obj+1}}};
        struct drm_plane_state plane[2]={{.fb=fb},{.fb=fb+1}};
        struct drm_crtc_state crtc={.active=true,.event=(void *)1};
        p.pipe.crtc.dev=&p.drm;p.pipe.crtc.state=&crtc;p.pipe.plane.state=plane+1;
        p.enabled=true;irq_enabled=vblank_enabled=1;irq_target=&p;
        frame_start_hook=simulate_frame_start;
        i[0x40/4]=i[0x44/4]=i[0x840/4]=obj[0].dma_addr;
        if(fault==1) frame_start_hook=NULL; /* IRQ delayed past polling */
        if(fault==2) shadow_read_hook=simulate_frame_start; /* IRQ before programming */
        if(fault==3) d[0x60/4]=s9p_shadow_mask(&p); /* prior request stuck */
        if(fault==4) flip_stale=1; /* request clear but active address stale */
        if(fault==5) vblank_error=1;
        if(fault==6) crtc.event=NULL; /* no userspace event */
        if(fault==7) obj[1].dma_addr=obj[0].dma_addr; /* same address */
        if(fault==8) {
            queued_crtc=(struct drm_crtc_state){.active=true,.event=(void *)2};
            event_sent_hook=swap_next_state;
        }
        s9p_decon_pipe_update(&p.pipe,plane);
        if(fault>=3 && fault<=5) {
            assert(p.flip_failed && error_logs && fb[0].refs==1 && fb[1].refs==1);
            assert(p.retained_fb==fb && p.retained_next_fb==fb+1 && !delivered);
            assert(p.flip_event && !crtc.event);
            int before=writes;
            crtc.event=(void *)3;
            s9p_decon_pipe_update(&p.pipe,plane);
            assert(writes==before && p.retained_fb==fb && p.retained_next_fb==fb+1);
            struct drm_atomic_commit a={.dev=&p.drm,.next=&crtc};
            assert(s9p_decon_atomic_commit(&p.drm,&a,false)==-EIO && !a.ordinary);
            crtc.active=false;
            assert(!s9p_decon_atomic_commit(&p.drm,&a,false) && a.ordinary);
            /* A dark panel or failed blank must not release DMA pins. */
            d[0x60/4]=s9p_shadow_mask(&p);
            s9p_decon_pipe_disable(&p.pipe);
            assert(p.flip_failed && fb[0].refs==1 && fb[1].refs==1 && !delivered);
            before=writes;
            s9p_decon_pipe_update(&p.pipe,plane);
            assert(writes==before && fb[0].refs==1 && fb[1].refs==1);
            /* Only a proven permanent replacement makes release safe. */
            d[0x60/4]=0;i[0x840/4]=p.black_dma;
            p.black_dma=0; /* blank itself returns early */
            p.enabled=true;vblank_enabled=1;
            s9p_decon_pipe_disable(&p.pipe);
            assert(p.flip_failed && fb[0].refs==1 && !delivered);
            p.black_dma=0xa0000000;
            p.preferred_width=720;crtc.active=true; /* skip blank, inspect active bank */
            p.enabled=true;vblank_enabled=1;
            s9p_decon_pipe_disable(&p.pipe);
            assert(!p.flip_failed && !p.retained_fb && !p.retained_next_fb);
            assert(!fb[0].refs && !fb[1].refs && delivered==1 && !vblank_refs);
            simulate_frame_start();assert(delivered==1);
            continue;
        }
        assert(!p.flip_failed && !fb[0].refs && !fb[1].refs && !error_logs);
        if(fault==1) {
            assert(!delivered && p.flip_event && vblank_refs==1);
            simulate_frame_start();
        }
        assert(delivered==(fault==6?0:1) && !p.flip_event && !vblank_refs);
        if(fault==2) assert(last_event_sequence==2);
        if(fault==8) {
            assert(p.pipe.crtc.state==&queued_crtc && queued_crtc.event==(void *)2);
            p.pipe.crtc.state=&crtc;
        }
        if(fault==0 || fault==8) {
            /* One real interrupt per alternating flip, including queued work. */
            for(int n=0;n<180;n++) {
                int target=n%2;
                p.pipe.plane.state=plane+target;crtc.event=(void *)1;
                int sequence=frame_sequence,events=delivered;
                s9p_decon_pipe_update(&p.pipe,plane+1-target);
                assert(delivered==events+1 && frame_sequence==sequence+1);
                assert(last_event_sequence==frame_sequence && !vblank_refs);
                assert(!fb[0].refs && !fb[1].refs);
            }
        }
        simulate_frame_start();assert(!vblank_refs);
        /* Publish a different event while handle_vblank runs. The IRQ's
         * earlier latch snapshot must never complete this newer event. */
        p.flip_event=(void *)1;p.flip_address=i[0x840/4];p.flip_cookie++;
        p.flip_vblank_ref=true;vblank_refs=1;
        int events=delivered;
        vblank_hook=replace_during_vblank;
        simulate_frame_start();
        assert(delivered==events && p.flip_event==(void *)2 && vblank_refs==1);
        simulate_frame_start();
        assert(delivered==events+1 && !p.flip_event && !vblank_refs);
    }
}
int main(void) {
    test_mode(720,1480,74);
    test_mode(1080,2220,30);
    mode=&s9p_native_mode;check_framebuffer();
    test_runtime(false);test_runtime(true);
    test_flip_completion(720);test_flip_completion(1080);test_flip_completion(1440);
}
'''

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test-fhd'
    subprocess.run(['cc', '-x', 'c', '-std=gnu11', '-O2', '-Wall', '-Werror',
                    '-fsanitize=undefined', '-fno-sanitize-recover=all', '-o', exe, '-'],
                   input=code, text=True, check=True)
    output = subprocess.run([exe], timeout=10, check=True, stdout=subprocess.PIPE, text=True).stdout

tail = function('s9p-decon.c', 'static void s9p_decon_commit_tail(')
assert 'drm_atomic_helper_wait_for_flip_done(drm, state);' in tail
assert 'drm_atomic_helper_wait_for_vblanks' not in tail
assert '.atomic_commit_tail = s9p_decon_commit_tail' in (SOURCE / 's9p-decon.c').read_text()

# Mode reporting must not pass 1080 through CVT's eight-pixel rounding.
mode = function('s9p-decon.c', 'static int s9p_decon_get_modes(')
assert 'drm_cvt_mode' not in mode and 'drm_mode_create(' in mode
assert 'static unsigned int s9p_resolution = 720;' in (SOURCE / 's9p-decon.c').read_text()
assert 's9p-dsu.o' in (SOURCE / 'Makefile').read_text()

# Freeze all 128 panel PPS bytes, including the zero-filled tail, against the
# Samsung STAR2 DSU tables. No donor checkout is needed to run the test.
expected = bytes.fromhex('''
    11 00 00 89 30 80 0b 90 05 a0 00 28 02 d0 02 d0
    02 00 02 68 00 20 04 6c 00 0a 00 0c 02 77 01 e9
    18 00 10 f0 03 0c 20 00 06 0b 0b 33 0e 1c 2a 38
    46 54 62 69 70 77 79 7b 7d 7e 01 02 01 00 09 40
    09 be 19 fc 19 fa 19 f8 1a 38 1a 78 1a b6 2a f6
    2b 34 2b 74 3b 74 6b f4
''').ljust(128, b'\0')
tables = {'1440': expected}
for width, fields in {
        '1080': ('08 ac 04 38 00 1e 02 1c 02 1c', '02 0e', '02 e3 00 07', '03 50 03 64'),
        '720': ('05 c8 02 d0 00 4a 01 68 01 68', '01 b4', '05 ba 00 05', '01 51 02 10'),
}.items():
    table = bytearray(expected)
    for start, data in zip((6, 18, 22, 28), fields):
        value = bytes.fromhex(data)
        table[start:start + len(value)] = value
    tables[width] = table
seen = set()
for line in output.splitlines():
    width, payload = line.split()
    assert bytes.fromhex(payload) == tables[width], width
    seen.add(width)
assert seen == set(tables)
print('720p/1080p/1440p: all six atomic transitions, blocking and nonblocking commits, '
      'G0 DMA/DPP geometry, three transfers, flips, rollback, padded pitches, '
      'exact modes, panel PPS tables, wake cycles, IRQ-timed flips, stale IRQs, '
      'vblank reference failures and retained DMA buffers passed')
