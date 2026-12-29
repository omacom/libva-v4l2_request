/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Offline tests for the V4L2 stateful encode path (src/encode.c). No hardware. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include "v4l2_request.h"

#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>

#ifndef V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY
#define V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY	(V4L2_CID_MPEG_BASE + 645)
#define V4L2_MPEG_VIDEO_BITRATE_MODE_CQ		2
#endif

#define FD_BASE		2000
#define MAX_FDS		128
#define MAX_MAPS	64
#define CAP_SIZE	4096

enum fd_kind {
	FD_NONE = 0,
	FD_ENC,
	FD_DEC,
	FD_DMABUF,
};

struct mock_fd {
	enum fd_kind kind;
	bool live;
	unsigned int gen;
	bool out_streaming;
	bool cap_streaming;
	bool out_queued;
	uint32_t cap_queued;
	uint32_t cap_ready;
	uint32_t cap_count;
	void *cap_maps[4];
	size_t cap_sizes[4];
	uint32_t coded_fmt;
};

struct mock_map {
	void *ptr;
	size_t len;
};

static struct mock_fd fds[MAX_FDS];
static struct mock_map maps[MAX_MAPS];

/* Configurable mock encoder behaviour */
static bool enc_present = true;
static bool enc_h264 = true;
static bool enc_hevc = true;
static bool enc_has_frmsize;
static struct v4l2_frmsize_stepwise enc_frmsize;
static uint32_t enc_round_pitch;
static int fail_ctrl_id;
static int fail_ctrl_errno;
static bool fail_ctrl_only_streaming;
static bool queryctrl_bframes_absent;
static int fail_sparm_errno;
static bool fail_sparm_only_streaming;
static int fail_qbuf_type = -1;
static int fail_dqbuf_type = -1;
static int fail_dqbuf_errno = EIO;
static uint32_t cap_dqbuf_flags;
static uint32_t payload_size = 32;
static uint8_t payload_byte = 0x5a;

/* Counters for verification */
static unsigned int sparm_calls;
static uint32_t last_fps_num, last_fps_den;
static unsigned int gop_calls;
static int32_t last_gop;
static unsigned int enc_opens;

int __real_open(const char *path, int flags, ...);
int __real_open64(const char *path, int flags, ...);
int __real___open_2(const char *path, int flags);
int __real___open64_2(const char *path, int flags);
int __real_close(int fd);
int __real_ioctl(int fd, unsigned long request, ...);
int __real_poll(struct pollfd *pfd, nfds_t nfds, int timeout);
void *__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
void *__real_mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off);
int __real_munmap(void *addr, size_t len);

static bool is_mock_fd(int fd)
{
	return fd >= FD_BASE;
}

static struct mock_fd *fd_get(int fd)
{
	assert(is_mock_fd(fd));
	unsigned int v = (unsigned int)(fd - FD_BASE);
	unsigned int idx = v % MAX_FDS;
	unsigned int gen = v / MAX_FDS;
	assert(fds[idx].live && fds[idx].gen == gen);
	return &fds[idx];
}

static int fd_alloc(enum fd_kind kind)
{
	for (unsigned int i = 0; i < MAX_FDS; i++) {
		if (!fds[i].live) {
			unsigned int gen = fds[i].gen + 1;
			memset(&fds[i], 0, sizeof(fds[i]));
			fds[i].kind = kind;
			fds[i].live = true;
			fds[i].gen = gen;
			return FD_BASE + (int)(gen * MAX_FDS + i);
		}
	}
	abort();
}

static unsigned int live_fds(void)
{
	unsigned int n = 0;
	for (unsigned int i = 0; i < MAX_FDS; i++)
		if (fds[i].live)
			n++;
	return n;
}

static unsigned int live_maps(void)
{
	unsigned int n = 0;
	for (unsigned int i = 0; i < MAX_MAPS; i++)
		if (maps[i].ptr)
			n++;
	return n;
}

int __wrap_open(const char *path, int flags, ...)
{
	mode_t mode = 0;
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	if (!strncmp(path, "/dev/video", 10)) {
		if (enc_present && !strcmp(path, "/dev/video0")) {
			enc_opens++;
			return fd_alloc(FD_ENC);
		}
		errno = ENOENT;
		return -1;
	}
	if (!strcmp(path, "model-decoder"))
		return fd_alloc(FD_DEC);
	return __real_open(path, flags, mode);
}

int __wrap_open64(const char *path, int flags, ...)
{
	mode_t mode = 0;
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	return __wrap_open(path, flags, mode);
}

int __wrap___open_2(const char *path, int flags)
{
	return __wrap_open(path, flags);
}

int __wrap___open64_2(const char *path, int flags)
{
	return __wrap_open(path, flags);
}

int __wrap_close(int fd)
{
	if (!is_mock_fd(fd))
		return __real_close(fd);
	struct mock_fd *f = fd_get(fd);
	f->live = false;
	return 0;
}

void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	if (!is_mock_fd(fd))
		return __real_mmap(addr, len, prot, flags, fd, off);
	(void)addr;
	(void)prot;
	(void)flags;
	struct mock_fd *f = fd_get(fd);
	void *p = __real_mmap(NULL, len, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(p != MAP_FAILED);
	if (f->kind == FD_ENC) {
		unsigned int idx = (unsigned int)(off / CAP_SIZE);
		assert(idx < 4);
		f->cap_maps[idx] = p;
		f->cap_sizes[idx] = len;
	}
	for (unsigned int i = 0; i < MAX_MAPS; i++) {
		if (!maps[i].ptr) {
			maps[i].ptr = p;
			maps[i].len = len;
			return p;
		}
	}
	abort();
}

void *__wrap_mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	return __wrap_mmap(addr, len, prot, flags, fd, off);
}

int __wrap_munmap(void *addr, size_t len)
{
	for (unsigned int i = 0; i < MAX_MAPS; i++) {
		if (maps[i].ptr == addr) {
			assert(maps[i].len == len);
			maps[i].ptr = NULL;
			return __real_munmap(addr, len);
		}
	}
	return __real_munmap(addr, len);
}

int __wrap_poll(struct pollfd *pfd, nfds_t nfds, int timeout)
{
	if (nfds == 1 && is_mock_fd(pfd[0].fd)) {
		fd_get(pfd[0].fd);
		pfd[0].revents = POLLIN | POLLOUT;
		return 1;
	}
	return __real_poll(pfd, nfds, timeout);
}

int __wrap___poll_chk(struct pollfd *pfd, nfds_t nfds, int timeout, size_t fdslen)
{
	(void)fdslen;
	return __wrap_poll(pfd, nfds, timeout);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	va_list ap;
	void *arg;

	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (!is_mock_fd(fd))
		return __real_ioctl(fd, request, arg);

	struct mock_fd *f = fd_get(fd);
	if (f->kind == FD_DEC) {
		if (request == VIDIOC_EXPBUF) {
			struct v4l2_exportbuffer *e = arg;
			e->fd = fd_alloc(FD_DMABUF);
			return 0;
		}
		errno = ENOTTY;
		return -1;
	}

	assert(f->kind == FD_ENC);
	switch (request) {
	case VIDIOC_QUERYCAP: {
		struct v4l2_capability *cap = arg;
		memset(cap, 0, sizeof(*cap));
		strcpy((char *)cap->driver, "mock-enc");
		strcpy((char *)cap->card, "Mock Encoder");
		cap->capabilities = V4L2_CAP_DEVICE_CAPS | V4L2_CAP_STREAMING |
				    V4L2_CAP_VIDEO_M2M_MPLANE;
		cap->device_caps = V4L2_CAP_STREAMING | V4L2_CAP_VIDEO_M2M_MPLANE;
		return 0;
	}
	case VIDIOC_ENUM_FMT: {
		struct v4l2_fmtdesc *d = arg;
		if (d->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
			if (d->index == 0) {
				d->pixelformat = V4L2_PIX_FMT_NV12;
				return 0;
			}
		} else if (d->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			uint32_t list[2];
			unsigned int n = 0;
			if (enc_h264) list[n++] = V4L2_PIX_FMT_H264;
			if (enc_hevc) list[n++] = V4L2_PIX_FMT_HEVC;
			if (d->index < n) {
				d->pixelformat = list[d->index];
				return 0;
			}
		}
		errno = EINVAL;
		return -1;
	}
	case VIDIOC_ENUM_FRAMESIZES: {
		struct v4l2_frmsizeenum *fs = arg;
		if (!enc_has_frmsize) {
			errno = ENOTTY;
			return -1;
		}
		if (fs->index > 0) {
			errno = EINVAL;
			return -1;
		}
		fs->type = V4L2_FRMSIZE_TYPE_STEPWISE;
		fs->stepwise = enc_frmsize;
		return 0;
	}
	case VIDIOC_S_FMT: {
		struct v4l2_format *fmt = arg;
		if (fmt->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			f->coded_fmt = fmt->fmt.pix_mp.pixelformat;
			fmt->fmt.pix_mp.num_planes = 1;
			fmt->fmt.pix_mp.plane_fmt[0].sizeimage = CAP_SIZE;
			return 0;
		}
		if (fmt->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
			fmt->fmt.pix_mp.num_planes = 1;
			if (enc_round_pitch)
				fmt->fmt.pix_mp.plane_fmt[0].bytesperline = enc_round_pitch;
			return 0;
		}
		errno = EINVAL;
		return -1;
	}
	case VIDIOC_S_SELECTION:
		return 0;
	case VIDIOC_S_PARM: {
		struct v4l2_streamparm *p = arg;
		sparm_calls++;
		if (fail_sparm_errno &&
		    (!fail_sparm_only_streaming || f->out_streaming)) {
			errno = fail_sparm_errno;
			return -1;
		}
		last_fps_den = p->parm.output.timeperframe.numerator;
		last_fps_num = p->parm.output.timeperframe.denominator;
		return 0;
	}
	case VIDIOC_QUERYCTRL: {
		struct v4l2_queryctrl *qc = arg;
		if (qc->id == V4L2_CID_MPEG_VIDEO_B_FRAMES && queryctrl_bframes_absent) {
			errno = EINVAL;
			return -1;
		}
		return 0;
	}
	case VIDIOC_S_CTRL: {
		struct v4l2_control *c = arg;
		if ((int)c->id == V4L2_CID_MPEG_VIDEO_GOP_SIZE) {
			gop_calls++;
			if (!fail_ctrl_id || fail_ctrl_id != (int)c->id ||
			    (fail_ctrl_only_streaming && !f->out_streaming))
				last_gop = c->value;
		}
		if (fail_ctrl_id && (int)c->id == fail_ctrl_id &&
		    (!fail_ctrl_only_streaming || f->out_streaming)) {
			errno = fail_ctrl_errno ? fail_ctrl_errno : EINVAL;
			return -1;
		}
		return 0;
	}
	case VIDIOC_REQBUFS: {
		struct v4l2_requestbuffers *rb = arg;
		if (rb->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
			f->cap_count = rb->count;
		return 0;
	}
	case VIDIOC_QUERYBUF: {
		struct v4l2_buffer *b = arg;
		assert(b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		b->m.planes[0].length = CAP_SIZE;
		b->m.planes[0].m.mem_offset = b->index * CAP_SIZE;
		return 0;
	}
	case VIDIOC_STREAMON: {
		enum v4l2_buf_type *t = arg;
		if (*t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
			f->out_streaming = true;
		else
			f->cap_streaming = true;
		return 0;
	}
	case VIDIOC_STREAMOFF: {
		enum v4l2_buf_type *t = arg;
		if (*t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
			f->out_streaming = false;
		else
			f->cap_streaming = false;
		return 0;
	}
	case VIDIOC_QBUF: {
		struct v4l2_buffer *b = arg;
		if (fail_qbuf_type >= 0 && (int)b->type == fail_qbuf_type) {
			errno = EIO;
			return -1;
		}
		if (b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			f->cap_queued |= 1u << b->index;
			return 0;
		}
		if (b->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
			assert(f->out_streaming && f->cap_streaming);
			f->out_queued = true;
			/* Produce a coded picture in the first queued capture slot. */
			for (unsigned int i = 0; i < f->cap_count; i++) {
				if (f->cap_queued & (1u << i)) {
					f->cap_queued &= ~(1u << i);
					f->cap_ready |= 1u << i;
					assert(f->cap_maps[i]);
					memset(f->cap_maps[i], payload_byte,
					       payload_size <= CAP_SIZE ? payload_size : CAP_SIZE);
					((uint8_t *)f->cap_maps[i])[0] = 0x00;
					((uint8_t *)f->cap_maps[i])[1] = 0x00;
					((uint8_t *)f->cap_maps[i])[2] = 0x00;
					((uint8_t *)f->cap_maps[i])[3] = 0x01;
					break;
				}
			}
			return 0;
		}
		errno = EINVAL;
		return -1;
	}
	case VIDIOC_DQBUF: {
		struct v4l2_buffer *b = arg;
		if (fail_dqbuf_type >= 0 && (int)b->type == fail_dqbuf_type) {
			errno = fail_dqbuf_errno;
			return -1;
		}
		if (b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			for (unsigned int i = 0; i < f->cap_count; i++) {
				if (f->cap_ready & (1u << i)) {
					f->cap_ready &= ~(1u << i);
					b->index = i;
					b->flags = cap_dqbuf_flags;
					b->m.planes[0].bytesused = payload_size;
					b->m.planes[0].data_offset = 0;
					return 0;
				}
			}
			errno = EAGAIN;
			return -1;
		}
		if (b->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
			if (!f->out_queued) {
				errno = EAGAIN;
				return -1;
			}
			f->out_queued = false;
			b->index = 0;
			return 0;
		}
		errno = EINVAL;
		return -1;
	}
	default:
		errno = ENOTTY;
		return -1;
	}
}

static struct v4l2r_driver *drv;
static struct VADriverContext va;
static struct VADriverVTable table;

static void reset_mock(void)
{
	enc_present = true;
	enc_h264 = true;
	enc_hevc = true;
	enc_has_frmsize = false;
	memset(&enc_frmsize, 0, sizeof(enc_frmsize));
	enc_round_pitch = 0;
	fail_ctrl_id = 0;
	fail_ctrl_errno = 0;
	fail_ctrl_only_streaming = false;
	queryctrl_bframes_absent = false;
	fail_sparm_errno = 0;
	fail_sparm_only_streaming = false;
	fail_qbuf_type = -1;
	fail_dqbuf_type = -1;
	fail_dqbuf_errno = EIO;
	cap_dqbuf_flags = 0;
	payload_size = 32;
	payload_byte = 0x5a;
	sparm_calls = 0;
	last_fps_num = last_fps_den = 0;
	gop_calls = 0;
	last_gop = 0;
	enc_opens = 0;
	unsetenv("V4L2R_NO_ENCODE");
}

static void driver_setup(void)
{
	drv = calloc(1, sizeof(*drv));
	assert(drv);
	memset(&va, 0, sizeof(va));
	memset(&table, 0, sizeof(table));
	va.pDriverData = drv;
	va.vtable = &table;
	assert(!pthread_mutex_init(&drv->mutex, NULL));
	assert(!pthread_mutex_init(&drv->api_mutex, NULL));
	assert(!v4l2r_handles_init(&drv->configs, V4L2R_ID_OFFSET_CONFIG));
	assert(!v4l2r_handles_init(&drv->contexts, V4L2R_ID_OFFSET_CONTEXT));
	assert(!v4l2r_handles_init(&drv->surfaces, V4L2R_ID_OFFSET_SURFACE));
	assert(!v4l2r_handles_init(&drv->buffers, V4L2R_ID_OFFSET_BUFFER));
	assert(!v4l2r_handles_init(&drv->images, V4L2R_ID_OFFSET_IMAGE));
	drv->converter_probed = true;
	drv->has_converter = false;
	table.vaCreateSurfaces = v4l2r_CreateSurfaces;
	table.vaQuerySurfaceAttributes = v4l2r_QuerySurfaceAttributes;
	v4l2r_lock_surface_api(&table);
}

static void driver_teardown(void)
{
	v4l2r_handles_destroy(&drv->configs);
	v4l2r_handles_destroy(&drv->contexts);
	v4l2r_handles_destroy(&drv->surfaces);
	v4l2r_handles_destroy(&drv->buffers);
	v4l2r_handles_destroy(&drv->images);
	pthread_mutex_destroy(&drv->api_mutex);
	pthread_mutex_destroy(&drv->mutex);
	free(drv);
	drv = NULL;
	assert(live_fds() == 0);
	assert(live_maps() == 0);
}

static VASurfaceID make_nv12_surface(unsigned int w, unsigned int h, unsigned int pitch)
{
	VASurfaceID sid = VA_INVALID_ID;
	assert(table.vaCreateSurfaces(&va, w, h, VA_RT_FORMAT_YUV420, 1, &sid) ==
	       VA_STATUS_SUCCESS);
	struct v4l2r_surface *s = V4L2R_SURFACE(drv, sid);
	assert(s);
	struct v4l2r_surface_backing *bk = calloc(1, sizeof(*bk));
	assert(bk);
	bk->pixelformat = V4L2_PIX_FMT_NV12;
	bk->width = w;
	bk->height = h;
	bk->pitch = pitch;
	bk->nb_planes = 1;
	bk->plane_size[0] = pitch * (h + (h + 1) / 2);
	bk->dmabuf_fd[0] = fd_alloc(FD_DMABUF);
	for (unsigned int p = 1; p < VIDEO_MAX_PLANES; p++)
		bk->dmabuf_fd[p] = -1;
	s->backing = bk;
	s->status = VASurfaceReady;
	s->decode_status = VA_STATUS_SUCCESS;
	return sid;
}

static VAStatus submit_h264_frame(VAContextID ctx_id, VASurfaceID sid,
				  VABufferID coded_id, uint32_t intra_period,
				  uint32_t fps_num, uint32_t fps_den, bool send_fps)
{
	VAEncSequenceParameterBufferH264 seq = {
		.intra_period = intra_period,
		.intra_idr_period = intra_period,
		.bits_per_second = 4000000,
	};
	VAEncPictureParameterBufferH264 pic = {
		.coded_buf = coded_id,
		.pic_init_qp = 26,
		.pic_fields.bits.idr_pic_flag = 1,
	};
	VABufferID seq_id = VA_INVALID_ID, pic_id = VA_INVALID_ID, fr_id = VA_INVALID_ID;
	VABufferID bufs[3];
	int n = 0;

	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncSequenceParameterBufferType,
				  sizeof(seq), 1, &seq, &seq_id) == VA_STATUS_SUCCESS);
	bufs[n++] = seq_id;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncPictureParameterBufferType,
				  sizeof(pic), 1, &pic, &pic_id) == VA_STATUS_SUCCESS);
	bufs[n++] = pic_id;
	if (send_fps) {
		uint64_t misc_raw[(sizeof(VAEncMiscParameterBuffer) +
				   sizeof(VAEncMiscParameterFrameRate) + 7) / 8];
		memset(misc_raw, 0, sizeof(misc_raw));
		VAEncMiscParameterBuffer *hdr = (void *)misc_raw;
		VAEncMiscParameterFrameRate fr = {
			.framerate = (fps_num & 0xffffu) | ((fps_den & 0xffffu) << 16),
		};
		hdr->type = VAEncMiscParameterTypeFrameRate;
		memcpy(hdr->data, &fr, sizeof(fr));
		assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncMiscParameterBufferType,
					  sizeof(VAEncMiscParameterBuffer) + sizeof(fr),
					  1, misc_raw, &fr_id) == VA_STATUS_SUCCESS);
		bufs[n++] = fr_id;
	}

	assert(table.vaBeginPicture(&va, ctx_id, sid) == VA_STATUS_SUCCESS);
	assert(table.vaRenderPicture(&va, ctx_id, bufs, n) == VA_STATUS_SUCCESS);
	VAStatus st = table.vaEndPicture(&va, ctx_id);

	assert(v4l2r_DestroyBuffer(&va, seq_id) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyBuffer(&va, pic_id) == VA_STATUS_SUCCESS);
	if (fr_id != VA_INVALID_ID)
		assert(v4l2r_DestroyBuffer(&va, fr_id) == VA_STATUS_SUCCESS);
	return st;
}

static void test_discovery_profiles(void)
{
	/* Encoder-only HEVC host (no decoders at all): HEVCMain must appear in
	 * QueryConfigProfiles without duplicates. */
	enc_h264 = false;
	enc_hevc = true;
	driver_setup();

	VAProfile profiles[V4L2R_MAX_PROFILES];
	int n = 0;
	assert(v4l2r_QueryConfigProfiles(&va, profiles, &n) == VA_STATUS_SUCCESS);
	int hevc_count = 0, h264_count = 0;
	for (int i = 0; i < n; i++) {
		if (profiles[i] == VAProfileHEVCMain)
			hevc_count++;
		if (profiles[i] == VAProfileH264Main)
			h264_count++;
	}
	assert(hevc_count == 1 && h264_count == 0);

	VAEntrypoint ep[4];
	int ne = 0;
	assert(v4l2r_QueryConfigEntrypoints(&va, VAProfileHEVCMain, ep, &ne) ==
	       VA_STATUS_SUCCESS);
	assert(ne == 1 && ep[0] == VAEntrypointEncSlice);

	driver_teardown();

	/* V4L2R_NO_ENCODE=1 hides the encoder completely. */
	reset_mock();
	setenv("V4L2R_NO_ENCODE", "1", 1);
	driver_setup();
	n = 0;
	assert(v4l2r_QueryConfigProfiles(&va, profiles, &n) == VA_STATUS_SUCCESS);
	for (int i = 0; i < n; i++)
		assert(profiles[i] == VAProfileNone);
	driver_teardown();
}

static void test_dimensions(void)
{
	driver_setup();

	VAConfigID h264_cfg = VA_INVALID_ID, hevc_cfg = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264Main, VAEntrypointEncSlice,
				  NULL, 0, &h264_cfg) == VA_STATUS_SUCCESS);
	assert(v4l2r_CreateConfig(&va, VAProfileHEVCMain, VAEntrypointEncSlice,
				  NULL, 0, &hevc_cfg) == VA_STATUS_SUCCESS);

	/* Without ENUM_FRAMESIZES (ENOTTY), bounds match encoder attributes. */
	VASurfaceAttrib attrs[8];
	unsigned int count = 8;
	assert(table.vaQuerySurfaceAttributes(&va, h264_cfg, attrs, &count) ==
	       VA_STATUS_SUCCESS);
	int min_w = 0, min_h = 0, max_w = 0, max_h = 0;
	for (unsigned int i = 0; i < count; i++) {
		if (attrs[i].type == VASurfaceAttribMinWidth) min_w = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMinHeight) min_h = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMaxWidth) max_w = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMaxHeight) max_h = attrs[i].value.value.i;
	}
	assert(min_w == 1 && min_h == 1 && max_w == 4096 && max_h == 4096);

	count = 8;
	assert(table.vaQuerySurfaceAttributes(&va, hevc_cfg, attrs, &count) ==
	       VA_STATUS_SUCCESS);
	min_w = min_h = max_w = max_h = 0;
	for (unsigned int i = 0; i < count; i++) {
		if (attrs[i].type == VASurfaceAttribMinWidth) min_w = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMinHeight) min_h = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMaxWidth) max_w = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMaxHeight) max_h = attrs[i].value.value.i;
	}
	assert(min_w == 1 && min_h == 1 && max_w == 4096 && max_h == 2304);

	/* With kernel ENUM_FRAMESIZES, min is adopted and max is clamped. */
	enc_has_frmsize = true;
	enc_frmsize = (struct v4l2_frmsize_stepwise){
		.min_width = 64, .max_width = 8192, .step_width = 16,
		.min_height = 64, .max_height = 1080, .step_height = 16,
	};
	count = 8;
	assert(table.vaQuerySurfaceAttributes(&va, hevc_cfg, attrs, &count) ==
	       VA_STATUS_SUCCESS);
	min_w = min_h = max_w = max_h = 0;
	for (unsigned int i = 0; i < count; i++) {
		if (attrs[i].type == VASurfaceAttribMinWidth) min_w = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMinHeight) min_h = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMaxWidth) max_w = attrs[i].value.value.i;
		if (attrs[i].type == VASurfaceAttribMaxHeight) max_h = attrs[i].value.value.i;
	}
	/* 1080 rounds down to the 16-pixel step from min_height 64: 64 + 63*16 = 1072. */
	assert(min_w == 64 && min_h == 64 && max_w == 4096 && max_h == 1072);

	assert(v4l2r_DestroyConfig(&va, h264_cfg) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, hevc_cfg) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_h264_job(void)
{
	driver_setup();

	VAConfigAttrib attr = { .type = VAConfigAttribEncPackedHeaders };
	assert(v4l2r_GetConfigAttributes(&va, VAProfileH264High, VAEntrypointEncSlice,
					 &attr, 1) == VA_STATUS_SUCCESS);
	assert(attr.value == VA_ENC_PACKED_HEADER_SEQUENCE);

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx_id = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264High, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx_id) ==
	       VA_STATUS_SUCCESS);

	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID coded_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	payload_size = 48;
	payload_byte = 0xab;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 60, 1, true) ==
	       VA_STATUS_SUCCESS);

	void *mapped = NULL;
	assert(v4l2r_MapBuffer(&va, coded_id, &mapped) == VA_STATUS_SUCCESS);
	VACodedBufferSegment *seg = mapped;
	assert(seg->size == 48 && seg->status == 0);
	const uint8_t *bytes = seg->buf;
	assert(bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x00 && bytes[3] == 0x01);
	assert(bytes[4] == 0xab && bytes[47] == 0xab);
	assert(v4l2r_UnmapBuffer(&va, coded_id) == VA_STATUS_SUCCESS);

	/* Coded buffer smaller than coded output sets SLICE_OVERFLOW_MASK. */
	VABufferID small_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 16, 1,
				  NULL, &small_id) == VA_STATUS_SUCCESS);
	assert(submit_h264_frame(ctx_id, sid, small_id, 30, 60, 1, false) ==
	       VA_STATUS_SUCCESS);
	assert(v4l2r_MapBuffer(&va, small_id, &mapped) == VA_STATUS_SUCCESS);
	seg = mapped;
	assert(seg->size == 16 &&
	       (seg->status & VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK));
	assert(v4l2r_UnmapBuffer(&va, small_id) == VA_STATUS_SUCCESS);

	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyBuffer(&va, small_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_hevc_job(void)
{
	driver_setup();

	VAConfigAttrib attr = { .type = VAConfigAttribEncPackedHeaders };
	assert(v4l2r_GetConfigAttributes(&va, VAProfileHEVCMain, VAEntrypointEncSlice,
					 &attr, 1) == VA_STATUS_SUCCESS);
	assert(attr.value == VA_ENC_PACKED_HEADER_NONE);

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx_id = VA_INVALID_ID;
	VAConfigAttrib rc = { .type = VAConfigAttribRateControl, .value = VA_RC_CQP };
	assert(v4l2r_CreateConfig(&va, VAProfileHEVCMain, VAEntrypointEncSlice,
				  &rc, 1, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx_id) ==
	       VA_STATUS_SUCCESS);

	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID coded_id = VA_INVALID_ID, seq_id = VA_INVALID_ID, pic_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	VAEncSequenceParameterBufferHEVC seq = { .intra_period = 60, .intra_idr_period = 60 };
	VAEncPictureParameterBufferHEVC pic = { .coded_buf = coded_id, .pic_init_qp = 28 };
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncSequenceParameterBufferType,
				  sizeof(seq), 1, &seq, &seq_id) == VA_STATUS_SUCCESS);
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncPictureParameterBufferType,
				  sizeof(pic), 1, &pic, &pic_id) == VA_STATUS_SUCCESS);
	VABufferID bufs[2] = { seq_id, pic_id };

	payload_size = 64;
	payload_byte = 0xcd;
	assert(table.vaBeginPicture(&va, ctx_id, sid) == VA_STATUS_SUCCESS);
	assert(table.vaRenderPicture(&va, ctx_id, bufs, 2) == VA_STATUS_SUCCESS);
	assert(table.vaEndPicture(&va, ctx_id) == VA_STATUS_SUCCESS);

	void *mapped = NULL;
	assert(v4l2r_MapBuffer(&va, coded_id, &mapped) == VA_STATUS_SUCCESS);
	VACodedBufferSegment *seg = mapped;
	assert(seg->size == 64 && seg->status == 0);
	assert(((const uint8_t *)seg->buf)[63] == 0xcd);
	assert(v4l2r_UnmapBuffer(&va, coded_id) == VA_STATUS_SUCCESS);

	assert(v4l2r_DestroyBuffer(&va, seq_id) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyBuffer(&va, pic_id) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_hw_frame(void)
{
	driver_setup();

	/* Synthesize a surface owned by a decoder context with a CAPTURE buffer. */
	VAContextID dec_id = v4l2r_handles_alloc(&drv->contexts, sizeof(struct v4l2r_context));
	assert(dec_id != VA_INVALID_ID);
	struct v4l2r_context *dec_ctx = V4L2R_CONTEXT(drv, dec_id);
	dec_ctx->drv = drv;
	dec_ctx->id = dec_id;
	dec_ctx->video_fd = fd_alloc(FD_DEC);
	dec_ctx->media_fd = -1;
	dec_ctx->streaming = true;
	assert(!pthread_mutex_init(&dec_ctx->mutex, NULL));
	dec_ctx->capture_format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dec_ctx->capture_format.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	dec_ctx->capture_format.fmt.pix_mp.width = 128;
	dec_ctx->capture_format.fmt.pix_mp.height = 64;
	dec_ctx->capture_format.fmt.pix_mp.num_planes = 1;
	dec_ctx->capture_format.fmt.pix_mp.plane_fmt[0].bytesperline = 128;
	dec_ctx->capture_format.fmt.pix_mp.plane_fmt[0].sizeimage = 128 * 96;
	dec_ctx->nb_captures = 1;
	dec_ctx->captures[0].nb_planes = 1;
	dec_ctx->captures[0].plane_size[0] = 128 * 96;
	for (unsigned int p = 0; p < VIDEO_MAX_PLANES; p++)
		dec_ctx->captures[0].dmabuf_fd[p] = -1;

	VASurfaceID sid = VA_INVALID_ID;
	assert(table.vaCreateSurfaces(&va, 128, 64, VA_RT_FORMAT_YUV420, 1, &sid) ==
	       VA_STATUS_SUCCESS);
	struct v4l2r_surface *surf = V4L2R_SURFACE(drv, sid);
	surf->ctx = dec_ctx;
	surf->capture_index = 0;
	surf->status = VASurfaceReady;
	surf->decode_status = VA_STATUS_SUCCESS;
	dec_ctx->captures[0].surface = surf;

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID enc_id = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264Main, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &enc_id) ==
	       VA_STATUS_SUCCESS);
	VABufferID coded_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, enc_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	/* Active decode target must still be rejected as busy. */
	dec_ctx->in_picture = true;
	dec_ctx->pic.target = surf;
	assert(table.vaBeginPicture(&va, enc_id, sid) == VA_STATUS_ERROR_SURFACE_BUSY);
	dec_ctx->in_picture = false;
	dec_ctx->pic.target = NULL;

	/* Finished decoder surface encodes cleanly and keeps decoder ownership. */
	assert(submit_h264_frame(enc_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_SUCCESS);
	assert(surf->ctx == dec_ctx);

	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, enc_id) == VA_STATUS_SUCCESS);
	/* Clean up synthetic decoder context and surface. */
	if (dec_ctx->captures[0].dmabuf_fd[0] >= 0) {
		close(dec_ctx->captures[0].dmabuf_fd[0]);
		dec_ctx->captures[0].dmabuf_fd[0] = -1;
	}
	close(dec_ctx->video_fd);
	dec_ctx->video_fd = -1;
	surf->ctx = NULL;
	surf->capture_index = -1;
	dec_ctx->captures[0].surface = NULL;
	pthread_mutex_destroy(&dec_ctx->mutex);
	v4l2r_handles_free(&drv->contexts, dec_id);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_buffer_safety(void)
{
	driver_setup();

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx1 = VA_INVALID_ID, ctx2 = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264Main, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx1) ==
	       VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx2) ==
	       VA_STATUS_SUCCESS);

	/* Coded-buffer size that would wrap unsigned int must be rejected. */
	VABufferID bad_id = VA_INVALID_ID;
	unsigned int wrap_size = UINT_MAX - (unsigned int)sizeof(VACodedBufferSegment) + 2;
	assert(v4l2r_CreateBuffer(&va, ctx1, VAEncCodedBufferType, wrap_size, 1,
				  NULL, &bad_id) == VA_STATUS_ERROR_ALLOCATION_FAILED);

	/* Foreign coded buffer from ctx2 rejected by ctx1. */
	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID foreign_coded = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx2, VAEncCodedBufferType, 256, 1,
				  NULL, &foreign_coded) == VA_STATUS_SUCCESS);
	assert(submit_h264_frame(ctx1, sid, foreign_coded, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_INVALID_BUFFER);

	/* DestroySurfaces must fail with SURFACE_BUSY while encode holds input. */
	VABufferID own_coded = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx1, VAEncCodedBufferType, 256, 1,
				  NULL, &own_coded) == VA_STATUS_SUCCESS);
	assert(table.vaBeginPicture(&va, ctx1, sid) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_ERROR_SURFACE_BUSY);
	VAEncPictureParameterBufferH264 pic = { .coded_buf = own_coded };
	VABufferID pic_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx1, VAEncPictureParameterBufferType,
				  sizeof(pic), 1, &pic, &pic_id) == VA_STATUS_SUCCESS);
	assert(table.vaRenderPicture(&va, ctx1, &pic_id, 1) == VA_STATUS_SUCCESS);
	assert(table.vaEndPicture(&va, ctx1) == VA_STATUS_SUCCESS);

	assert(v4l2r_DestroyBuffer(&va, pic_id) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyBuffer(&va, own_coded) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyBuffer(&va, foreign_coded) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx1) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx2) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_pitch_mismatch(void)
{
	driver_setup();

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx_id = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264Main, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx_id) ==
	       VA_STATUS_SUCCESS);
	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID coded_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	/* Encoder rounds bytesperline to 192 while surface pitch is 128 -> reject. */
	enc_round_pitch = 192;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);

	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_reconfig_settings(void)
{
	driver_setup();

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx_id = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264Main, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx_id) ==
	       VA_STATUS_SUCCESS);
	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID coded_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	/* Frame 1: initial 30 fps, GOP 30. */
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, true) ==
	       VA_STATUS_SUCCESS);
	assert(last_fps_num == 30 && last_fps_den == 1 && last_gop == 30);
	unsigned int opens_after_f1 = enc_opens;

	/* Frame 2: live update to 60 fps and GOP 120 without reopen. */
	unsigned int sparm_before = sparm_calls, gop_before = gop_calls;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 120, 60, 1, true) ==
	       VA_STATUS_SUCCESS);
	assert(sparm_calls == sparm_before + 1 && gop_calls == gop_before + 1);
	assert(last_fps_num == 60 && last_fps_den == 1 && last_gop == 120);
	assert(enc_opens == opens_after_f1);

	/* Frame 3: EBUSY on streaming S_PARM triggers clean reopen with new fps. */
	fail_sparm_errno = EBUSY;
	fail_sparm_only_streaming = true;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 120, 24, 1, true) ==
	       VA_STATUS_SUCCESS);
	assert(enc_opens == opens_after_f1 + 1);
	assert(last_fps_num == 24 && last_fps_den == 1);

	/* Frame 4: EINVAL on GOP update fails instead of returning success. */
	fail_sparm_errno = 0;
	fail_ctrl_id = V4L2_CID_MPEG_VIDEO_GOP_SIZE;
	fail_ctrl_errno = EINVAL;
	fail_ctrl_only_streaming = true;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 90, 24, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);

	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_ctrl_errors(void)
{
	driver_setup();

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx_id = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264High, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx_id) ==
	       VA_STATUS_SUCCESS);
	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID coded_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	/* Rejecting H.264 profile must fail setup. */
	fail_ctrl_id = V4L2_CID_MPEG_VIDEO_H264_PROFILE;
	fail_ctrl_errno = EINVAL;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);

	/* Rejecting B_FRAMES=0 when control exists (QUERYCTRL succeeds) must fail. */
	fail_ctrl_id = V4L2_CID_MPEG_VIDEO_B_FRAMES;
	fail_ctrl_errno = EINVAL;
	queryctrl_bframes_absent = false;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);

	/* If QUERYCTRL reports B_FRAMES control absent (EINVAL), setup succeeds. */
	queryctrl_bframes_absent = true;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_SUCCESS);

	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

static void test_queue_errors(void)
{
	driver_setup();

	VAConfigID cfg_id = VA_INVALID_ID;
	VAContextID ctx_id = VA_INVALID_ID;
	assert(v4l2r_CreateConfig(&va, VAProfileH264Main, VAEntrypointEncSlice,
				  NULL, 0, &cfg_id) == VA_STATUS_SUCCESS);
	assert(table.vaCreateContext(&va, cfg_id, 128, 64, 0, NULL, 0, &ctx_id) ==
	       VA_STATUS_SUCCESS);
	VASurfaceID sid = make_nv12_surface(128, 64, 128);
	VABufferID coded_id = VA_INVALID_ID;
	assert(v4l2r_CreateBuffer(&va, ctx_id, VAEncCodedBufferType, 256, 1,
				  NULL, &coded_id) == VA_STATUS_SUCCESS);

	/* 1. OUTPUT QBUF error. */
	fail_qbuf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);
	fail_qbuf_type = -1;

	/* 2. CAPTURE DQBUF returns V4L2_BUF_FLAG_ERROR. */
	cap_dqbuf_flags = V4L2_BUF_FLAG_ERROR;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);
	cap_dqbuf_flags = 0;

	/* 3. CAPTURE DQBUF returns -EIO after OUTPUT QBUF succeeded. */
	fail_dqbuf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);

	/* 4. OUTPUT DQBUF returns -EIO after CAPTURE DQBUF succeeded. */
	fail_dqbuf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_ERROR_OPERATION_FAILED);
	fail_dqbuf_type = -1;

	/* 5. Next frame recovers cleanly with a fresh encoder instance. */
	assert(submit_h264_frame(ctx_id, sid, coded_id, 30, 30, 1, false) ==
	       VA_STATUS_SUCCESS);

	assert(v4l2r_DestroyBuffer(&va, coded_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroyContext(&va, ctx_id) == VA_STATUS_SUCCESS);
	assert(table.vaDestroySurfaces(&va, &sid, 1) == VA_STATUS_SUCCESS);
	assert(v4l2r_DestroyConfig(&va, cfg_id) == VA_STATUS_SUCCESS);
	driver_teardown();
}

int main(int argc, char **argv)
{
	struct rlimit core = {0, 0};
	assert(!setrlimit(RLIMIT_CORE, &core));
	assert(argc == 2);

	reset_mock();
	const char *t = argv[1];
	if (!strcmp(t, "discovery-profiles")) test_discovery_profiles();
	else if (!strcmp(t, "dimensions")) test_dimensions();
	else if (!strcmp(t, "h264-job")) test_h264_job();
	else if (!strcmp(t, "hevc-job")) test_hevc_job();
	else if (!strcmp(t, "hw-frame")) test_hw_frame();
	else if (!strcmp(t, "buffer-safety")) test_buffer_safety();
	else if (!strcmp(t, "pitch-mismatch")) test_pitch_mismatch();
	else if (!strcmp(t, "reconfig-settings")) test_reconfig_settings();
	else if (!strcmp(t, "ctrl-errors")) test_ctrl_errors();
	else if (!strcmp(t, "queue-errors")) test_queue_errors();
	else {
		fprintf(stderr, "unknown encode test case: %s\n", t);
		return 2;
	}
	return 0;
}
