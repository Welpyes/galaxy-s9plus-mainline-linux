// SPDX-License-Identifier: GPL-2.0-only
/* Optional on-phone test for the 720p STAR2 console. Only needs libc and
 * Linux UAPI headers. Keep the existing CRTC/connector/plane routing and
 * restore the console's framebuffer after each trip through the higher modes.
 */
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <err.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define PTR(p) ((uintptr_t)(p))
#define CHECK(op, arg) do { if (ioctl(fd, DRM_IOCTL_##op, arg) < 0) err(1, #op); } while (0)

static int fd;
static uint32_t objects[2], props[6];
static struct surface {
	uint32_t width, height, blob, fb;
} surfaces[] = { {720, 1480, 0, 0}, {1080, 2220, 0, 0}, {1440, 2960, 0, 0} };

static uint32_t property(uint32_t id, uint32_t type, const char *name)
{
	uint32_t ids[64];
	uint64_t values[64];
	struct drm_mode_obj_get_properties list = {
		.obj_id = id, .obj_type = type, .count_props = 64,
		.props_ptr = PTR(ids), .prop_values_ptr = PTR(values),
	};

	CHECK(MODE_OBJ_GETPROPERTIES, &list);
	if (list.count_props > 64)
		errx(1, "Unexpected property count");
	for (uint32_t i = 0; i < list.count_props; i++) {
		struct drm_mode_get_property p = { .prop_id = ids[i] };

		CHECK(MODE_GETPROPERTY, &p);
		if (!strcmp(name, p.name))
			return ids[i];
	}
	errx(1, "Missing %s", name);
}

static void pattern(struct surface *s, uint32_t colour)
{
	struct drm_mode_create_dumb buf = {
		.width = (s->width + 15) & ~15u, .height = s->height, .bpp = 32,
	};
	struct drm_mode_fb_cmd2 fb = {
		.width = s->width, .height = s->height, .pixel_format = DRM_FORMAT_XRGB8888,
	};
	struct drm_mode_map_dumb map = {0};

	CHECK(MODE_CREATE_DUMB, &buf);
	map.handle = fb.handles[0] = buf.handle;
	fb.pitches[0] = buf.pitch;
	CHECK(MODE_MAP_DUMB, &map);
	uint32_t *pixels = mmap(NULL, buf.size, PROT_WRITE, MAP_SHARED, fd, map.offset);
	if (pixels == MAP_FAILED)
		err(1, "mmap");
	for (uint32_t y = 0; y < s->height; y++) {
		for (uint32_t x = 0; x < s->width; x++) {
			int line = x % 90 < 3 || y % 90 < 3 || x >= s->width - 3 || y >= s->height - 3;

			pixels[y * (buf.pitch / 4) + x] = line ? 0xffaaaaaa : colour;
		}
	}
	munmap(pixels, buf.size);
	CHECK(MODE_ADDFB2, &fb);
	s->fb = fb.fb_id;
	printf("%ux%u test pattern, stride %u\n", s->width, s->height, buf.pitch);
}

static int apply(const struct surface *s, unsigned int flags, unsigned int seq)
{
	uint32_t counts[] = {1, 5};
	uint64_t values[] = {s->blob, s->fb, s->width << 16, s->height << 16, s->width, s->height};
	struct drm_mode_atomic req = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET | flags, .count_objs = 2,
		.objs_ptr = PTR(objects), .count_props_ptr = PTR(counts),
		.props_ptr = PTR(props), .prop_values_ptr = PTR(values), .user_data = seq,
	};
	struct drm_mode_crtc current = { .crtc_id = objects[0] };
	struct drm_event_vblank event;
	struct pollfd wait = { .fd = fd, .events = POLLIN };

	if (ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &req) < 0) {
		warn("atomic %ux%u, flags %#x", s->width, s->height, req.flags);
		return -1;
	}
	if (flags & DRM_MODE_ATOMIC_TEST_ONLY)
		return 0;
	if ((flags & DRM_MODE_PAGE_FLIP_EVENT) &&
	    (poll(&wait, 1, 3000) != 1 || !(wait.revents & POLLIN) ||
	     read(fd, &event, sizeof(event)) != sizeof(event) ||
	     event.base.type != DRM_EVENT_FLIP_COMPLETE || event.user_data != seq)) {
		warnx("Missing or unexpected flip event for step %u", seq);
		return -1;
	}
	if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &current) < 0 || !current.mode_valid ||
	    current.fb_id != s->fb || current.mode.hdisplay != s->width || current.mode.vdisplay != s->height) {
		warnx("CRTC readback failed for step %u", seq);
		return -1;
	}
	printf("Active: %ux%u, framebuffer %u\n", s->width, s->height, s->fb);
	return 0;
}

int main(int argc, char **argv)
{
	char driver[32] = {0};
	struct drm_version version = { .name = driver, .name_len = sizeof(driver) - 1 };
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	struct drm_mode_get_connector conn = { .count_modes = 3 };
	struct drm_mode_modeinfo modes[3];
	struct drm_mode_crtc original = {0};
	struct drm_mode_card_res res = {
		.count_crtcs = 1, .crtc_id_ptr = PTR(&objects[0]),
		.count_connectors = 1, .connector_id_ptr = PTR(&conn.connector_id),
	};
	struct drm_mode_get_plane_res planes = { .count_planes = 1, .plane_id_ptr = PTR(&objects[1]) };
	const char *names[] = {"FB_ID", "SRC_W", "SRC_H", "CRTC_W", "CRTC_H"};
	const unsigned int path[] = {1, 2, 0, 2, 1, 0};

	if (argc != 3 || strcmp(argv[1], "--cycle"))
		errx(2, "Usage: test-kms --cycle /dev/dri/cardN (active STAR2 TTY only)");
	setbuf(stdout, NULL);
	fd = open(argv[2], O_RDWR | O_CLOEXEC);
	if (fd < 0)
		err(1, "%s", argv[2]);
	CHECK(VERSION, &version);
	if (strcmp(driver, "exynos"))
		errx(1, "Expected exynos, got %s", driver);
	CHECK(SET_CLIENT_CAP, &cap);
	CHECK(MODE_GETRESOURCES, &res);
	CHECK(MODE_GETPLANERESOURCES, &planes);
	if (res.count_crtcs != 1 || res.count_connectors != 1 || planes.count_planes != 1)
		errx(1, "Expected one CRTC, one connector and one primary plane");
	conn.modes_ptr = PTR(modes);
	CHECK(MODE_GETCONNECTOR, &conn);
	if (conn.connector_type != DRM_MODE_CONNECTOR_DSI || conn.count_modes != 3)
		errx(1, "Expected three DSI modes");
	original.crtc_id = objects[0];
	CHECK(MODE_GETCRTC, &original);
	if (!original.mode_valid || original.mode.hdisplay != 720 || original.mode.vdisplay != 1480 ||
	    original.x || original.y || !original.fb_id)
		errx(1, "Start with the 720x1480 console active");
	surfaces[0].fb = original.fb_id;
	for (int n = 0; n < 3; n++) {
		struct surface *s = &surfaces[n];
		struct drm_mode_create_blob blob = { .length = sizeof(modes[0]) };

		for (int j = 0; j < 3; j++) {
			if (modes[j].hdisplay == s->width && modes[j].vdisplay == s->height &&
			    modes[j].vrefresh == 60 && !!(modes[j].type & DRM_MODE_TYPE_PREFERRED) == (n == 0))
				blob.data = PTR(&modes[j]);
		}
		if (!blob.data)
			errx(1, "Missing mode or wrong preference: %ux%u", s->width, s->height);
		CHECK(MODE_CREATEPROPBLOB, &blob);
		s->blob = blob.blob_id;
	}
	props[0] = property(objects[0], DRM_MODE_OBJECT_CRTC, "MODE_ID");
	for (int n = 0; n < 5; n++)
		props[n + 1] = property(objects[1], DRM_MODE_OBJECT_PLANE, names[n]);
	pattern(&surfaces[1], 0xff002060);
	pattern(&surfaces[2], 0xff004020);
	for (int n = 0; n < 3; n++)
		if (apply(&surfaces[n], DRM_MODE_ATOMIC_TEST_ONLY, 0))
			return 1;
	puts("All three test-only commits passed. Starting live cycle.");
	for (int n = 0; n < 6; n++) {
		unsigned int flags = DRM_MODE_PAGE_FLIP_EVENT;

		if (n >= 3)
			flags |= DRM_MODE_ATOMIC_NONBLOCK;
		if (apply(&surfaces[path[n]], flags, n + 1)) {
			if (apply(&surfaces[0], 0, 0))
				warnx("Console restoration failed");
			return 1;
		}
		sleep(2);
	}
	close(fd);
	puts("All six live transitions passed; console framebuffer restored.");
	return 0;
}
