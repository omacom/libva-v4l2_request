/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verify P010 backing probe controls and multi-codec sizing without hardware. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/resource.h>
#include <unistd.h>
#include "v4l2_request.h"

#define FOURCC_BASE v4l2_fourcc('B', 'A', 'S', 'E')
#define FOURCC_CLMP v4l2_fourcc('C', 'L', 'M', 'P')
#define FOURCC_WIDE v4l2_fourcc('W', 'I', 'D', 'E')
#define FOURCC_LAST v4l2_fourcc('L', 'A', 'S', 'T')

static unsigned int controls_seen;
static bool multicodec_mode;
static bool use_mplane;
static uint32_t current_coded;
static uint32_t current_out_w;
static uint32_t current_out_h;
static bool current_10bit;
static uint32_t created_sizeimage;
static uint32_t created_width;
static uint32_t created_height;
static unsigned int restore_seen;

static uint32_t multicodec_sizeimage(uint32_t coded, uint32_t w, uint32_t h, bool ten_bit)
{
    uint32_t base = w * h * 3u;
#if HAVE_V4L2_CTRL_AV1
    if (coded == V4L2_PIX_FMT_AV1_FRAME)
        return base + (ten_bit ? 0x40000u : 0x10000u);
#endif
#if HAVE_V4L2_CTRL_VP9
    if (coded == V4L2_PIX_FMT_VP9_FRAME)
        return base + (ten_bit ? 0x30000u : 0x10000u);
#endif
    if (coded == FOURCC_WIDE)
        return base + 0x20000u;
    (void)ten_bit;
    return base + 0x10000u;
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (request == VIDIOC_QUERYCAP) {
        ((struct v4l2_capability *)arg)->capabilities =
            use_mplane ? V4L2_CAP_VIDEO_M2M_MPLANE : V4L2_CAP_VIDEO_M2M;
        return 0;
    }

    if (request == VIDIOC_S_FMT) {
        struct v4l2_format *fmt = arg;

        if (V4L2_TYPE_IS_OUTPUT(fmt->type)) {
            if (!multicodec_mode)
                return 0;
            uint32_t w = use_mplane ? fmt->fmt.pix_mp.width : fmt->fmt.pix.width;
            uint32_t h = use_mplane ? fmt->fmt.pix_mp.height : fmt->fmt.pix.height;
            uint32_t coded = use_mplane ? fmt->fmt.pix_mp.pixelformat : fmt->fmt.pix.pixelformat;

            /* Every candidate and the post-loop restore must ask for the full requested size. */
            assert(w == 7680 && h == 4320);
            if (coded == FOURCC_BASE && current_coded == FOURCC_LAST)
                restore_seen++;
            current_coded = coded;
            current_10bit = false;
            if (coded == FOURCC_CLMP || coded == FOURCC_LAST) {
                w = 4096;
                h = 2176;
                if (use_mplane) {
                    fmt->fmt.pix_mp.width = w;
                    fmt->fmt.pix_mp.height = h;
                } else {
                    fmt->fmt.pix.width = w;
                    fmt->fmt.pix.height = h;
                }
            }
            current_out_w = w;
            current_out_h = h;
            return 0;
        }

        if (!multicodec_mode) {
            /* The single-codec probe only needs the preceding bit-depth control. */
            errno = EINVAL;
            return -1;
        }

        uint32_t size = multicodec_sizeimage(current_coded, current_out_w,
                                             current_out_h, current_10bit);
        if (use_mplane) {
            fmt->fmt.pix_mp.width = current_out_w;
            fmt->fmt.pix_mp.height = current_out_h;
            fmt->fmt.pix_mp.num_planes = 1;
            fmt->fmt.pix_mp.plane_fmt[0].bytesperline = current_out_w * 2u;
            fmt->fmt.pix_mp.plane_fmt[0].sizeimage = size;
        } else {
            fmt->fmt.pix.width = current_out_w;
            fmt->fmt.pix.height = current_out_h;
            fmt->fmt.pix.bytesperline = current_out_w * 2u;
            fmt->fmt.pix.sizeimage = size;
        }
        return 0;
    }

    if (request == VIDIOC_S_EXT_CTRLS) {
        struct v4l2_ext_controls *controls = arg;
        assert(controls->count == 1);
        struct v4l2_ext_control *control = controls->controls;
#if HAVE_V4L2_CTRL_H264
        if (control->id == V4L2_CID_STATELESS_H264_SPS) {
            const struct v4l2_ctrl_h264_sps *sps = control->ptr;
            assert(control->size == sizeof(*sps));
            assert(sps->profile_idc == 110 && sps->chroma_format_idc == 1);
            assert(sps->bit_depth_luma_minus8 == 2 && sps->bit_depth_chroma_minus8 == 2);
            if (!multicodec_mode) {
                assert(sps->pic_width_in_mbs_minus1 == 39);
                assert(sps->pic_height_in_map_units_minus1 == 22);
            }
            current_10bit = true;
            controls_seen++;
            return 0;
        }
#endif
#if HAVE_V4L2_CTRL_HEVC
        if (control->id == V4L2_CID_STATELESS_HEVC_SPS) {
            const struct v4l2_ctrl_hevc_sps *sps = control->ptr;
            assert(control->size == sizeof(*sps));
            if (!multicodec_mode) {
                assert(sps->pic_width_in_luma_samples == 640);
                assert(sps->pic_height_in_luma_samples == 360);
            }
            assert(sps->chroma_format_idc == 1);
            assert(sps->bit_depth_luma_minus8 == 2 && sps->bit_depth_chroma_minus8 == 2);
            current_10bit = true;
            controls_seen++;
            return 0;
        }
#endif
#if HAVE_V4L2_CTRL_VP9
        if (control->id == V4L2_CID_STATELESS_VP9_FRAME) {
            const struct v4l2_ctrl_vp9_frame *frame = control->ptr;
            assert(control->size == sizeof(*frame));
            assert(frame->profile == 2 && frame->bit_depth == 10);
            assert(frame->flags == (V4L2_VP9_FRAME_FLAG_X_SUBSAMPLING |
                                    V4L2_VP9_FRAME_FLAG_Y_SUBSAMPLING));
            current_10bit = true;
            controls_seen++;
            return 0;
        }
#endif
#if HAVE_V4L2_CTRL_AV1
        if (control->id == V4L2_CID_STATELESS_AV1_SEQUENCE) {
            const struct v4l2_ctrl_av1_sequence *seq = control->ptr;
            assert(control->size == sizeof(*seq));
            assert(seq->seq_profile == 0 && seq->bit_depth == 10);
            assert(seq->flags == (V4L2_AV1_SEQUENCE_FLAG_SUBSAMPLING_X |
                                  V4L2_AV1_SEQUENCE_FLAG_SUBSAMPLING_Y));
            current_10bit = true;
            controls_seen++;
            return 0;
        }
#endif
        assert(!"unexpected control");
        return -1;
    }

    if (multicodec_mode && request == VIDIOC_CREATE_BUFS) {
        struct v4l2_create_buffers *buffers = arg;
        assert(buffers->count == 1 && buffers->memory == V4L2_MEMORY_MMAP);
        if (use_mplane) {
            created_width = buffers->format.fmt.pix_mp.width;
            created_height = buffers->format.fmt.pix_mp.height;
            created_sizeimage = buffers->format.fmt.pix_mp.plane_fmt[0].sizeimage;
        } else {
            created_width = buffers->format.fmt.pix.width;
            created_height = buffers->format.fmt.pix.height;
            created_sizeimage = buffers->format.fmt.pix.sizeimage;
        }
        buffers->index = 0;
        return 0;
    }

    if (multicodec_mode && request == VIDIOC_QUERYBUF) {
        struct v4l2_buffer *buffer = arg;
        if (use_mplane) {
            buffer->length = 1;
            buffer->m.planes[0].length = created_sizeimage;
        } else {
            buffer->length = created_sizeimage;
        }
        return 0;
    }

    if (multicodec_mode && request == VIDIOC_EXPBUF) {
        struct v4l2_exportbuffer *exportbuffer = arg;
        int expfd = open("/dev/null", O_RDWR | O_CLOEXEC);
        assert(expfd >= 0);
        exportbuffer->fd = expfd;
        return 0;
    }

    assert(!"unexpected ioctl");
    return -1;
}

static void probe(uint32_t coded)
{
    struct v4l2r_driver drv = {.nb_decoders = 1};
    struct v4l2r_surface surface = {
        .fourcc = VA_FOURCC_P010, .width = 640, .height = 360,
    };
    multicodec_mode = false;
    use_mplane = false;
    snprintf(drv.decoders[0].video_path, sizeof(drv.decoders[0].video_path), "/dev/null");
    drv.decoders[0].pixelformats[0] = coded;
    drv.decoders[0].nb_pixelformats = 1;
    unsigned int before = controls_seen;
    assert(v4l2r_surface_alloc_backing(&drv, &surface) == VA_STATUS_ERROR_OPERATION_FAILED);
    assert(controls_seen == before + 1 && !surface.backing);
}

static void probe_multicodec(bool mplane, uint32_t candidate, uint32_t expected_size)
{
    struct v4l2r_driver drv = {.nb_decoders = 1};
    struct v4l2r_surface surface = {
        .fourcc = VA_FOURCC_P010, .width = 7680, .height = 4320,
    };

    multicodec_mode = true;
    use_mplane = mplane;
    current_coded = 0;
    current_out_w = 0;
    current_out_h = 0;
    current_10bit = false;
    created_sizeimage = 0;
    created_width = 0;
    created_height = 0;
    restore_seen = 0;

    snprintf(drv.decoders[0].video_path, sizeof(drv.decoders[0].video_path), "/dev/null");
    drv.decoders[0].pixelformats[0] = FOURCC_BASE;
    drv.decoders[0].pixelformats[1] = FOURCC_CLMP;
    drv.decoders[0].pixelformats[2] = candidate;
    drv.decoders[0].pixelformats[3] = FOURCC_LAST;
    drv.decoders[0].nb_pixelformats = 4;

    assert(v4l2r_surface_alloc_backing(&drv, &surface) == VA_STATUS_SUCCESS);
    assert(surface.backing != NULL);
    assert(restore_seen == 1);
    assert(created_width == 7680 && created_height == 4320);
    assert(created_sizeimage == expected_size);
    assert(surface.backing->plane_size[0] == expected_size);
    v4l2r_surface_free_backing(&surface);
}

int main(void)
{
    struct rlimit core = {0, 0};
    assert(!setrlimit(RLIMIT_CORE, &core));
#if HAVE_V4L2_CTRL_H264
    probe(V4L2_PIX_FMT_H264_SLICE);
#endif
#if HAVE_V4L2_CTRL_HEVC
    probe(V4L2_PIX_FMT_HEVC_SLICE);
#endif
#if HAVE_V4L2_CTRL_VP9
    probe(V4L2_PIX_FMT_VP9_FRAME);
#endif
#if HAVE_V4L2_CTRL_AV1
    probe(V4L2_PIX_FMT_AV1_FRAME);
#endif
    for (int mplane = 0; mplane <= 1; mplane++) {
        probe_multicodec(mplane, FOURCC_WIDE, 7680u * 4320u * 3u + 0x20000u);
#if HAVE_V4L2_CTRL_VP9
        probe_multicodec(mplane, V4L2_PIX_FMT_VP9_FRAME, 7680u * 4320u * 3u + 0x30000u);
#endif
#if HAVE_V4L2_CTRL_AV1
        probe_multicodec(mplane, V4L2_PIX_FMT_AV1_FRAME, 7680u * 4320u * 3u + 0x40000u);
#endif
    }
    return 0;
}
