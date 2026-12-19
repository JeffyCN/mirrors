/* Shared RGA conversion core.
 *
 * Extracted from the rgavideoconvert element so the rockchipmpp
 * decoder/encoder conversion tiers and the element describe frames
 * to librga through exactly the same mapping, stride and alignment
 * rules.  Compiled into each plugin that needs it (no cross-plugin
 * symbols). */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "gstrgautil.h"

#include <string.h>

GST_DEBUG_CATEGORY_STATIC (gst_rga_util_debug);
#define GST_CAT_DEFAULT gst_rga_util_debug

/* The formats both the driver and this mapping can describe; mirrors
 * the gst <-> rga format table of the legacy mpp conversion tier.
 *
 * The planar YUV formats stay out on purpose: this kernel's RGA
 * driver fails every 3-plane request with "failed to map job info"
 * (rk3588, legacy rga driver), so advertising them would turn a
 * link-time promise into a runtime error instead of a clean
 * not-negotiated and a videoconvert fallback.
 *
 * The packed 10-bit YUV formats (NV12_10LE40, NV16_10LE40) pass the
 * plane-0 byte stride directly as the RGA wstride (see the pixel
 * stride column: 0 = byte-unit wstride) and take 64-byte rows. */
const struct gst_rga_format_entry gst_rga_formats_[] = {
  {GST_VIDEO_FORMAT_NV12, RK_FORMAT_YCbCr_420_SP, 1, TRUE, 16, 1},
  {GST_VIDEO_FORMAT_NV21, RK_FORMAT_YCrCb_420_SP, 1, TRUE, 16, 1},
  {GST_VIDEO_FORMAT_NV16, RK_FORMAT_YCbCr_422_SP, 1, TRUE, 16, 0},
  {GST_VIDEO_FORMAT_NV61, RK_FORMAT_YCrCb_422_SP, 1, TRUE, 16, 0},
  /* Packed 4:2:2 is a per-core capability that even differs between
   * the two sides of a job on the same device, so this entry is
   * promised solely where the capability probe below answers for it. */
  {GST_VIDEO_FORMAT_UYVY, RK_FORMAT_UYVY_422, 2, TRUE, 16, 0},
  {GST_VIDEO_FORMAT_BGR16, RK_FORMAT_RGB_565, 2, FALSE, 16, 0},
  {GST_VIDEO_FORMAT_RGB16, RK_FORMAT_BGR_565, 2, FALSE, 16, 0},
  /* The 5-5-5 formats stay out: this driver advertises ARGB_5551 in
   * its capability list but fails every such job at commit time. */
  {GST_VIDEO_FORMAT_RGB, RK_FORMAT_RGB_888, 3, FALSE, 48, 0},
  {GST_VIDEO_FORMAT_BGR, RK_FORMAT_BGR_888, 3, FALSE, 48, 0},
  {GST_VIDEO_FORMAT_RGBA, RK_FORMAT_RGBA_8888, 4, FALSE, 16, 0},
  {GST_VIDEO_FORMAT_BGRA, RK_FORMAT_BGRA_8888, 4, FALSE, 16, 0},
  {GST_VIDEO_FORMAT_RGBx, RK_FORMAT_RGBX_8888, 4, FALSE, 16, 0},
  {GST_VIDEO_FORMAT_BGRx, RK_FORMAT_BGRX_8888, 4, FALSE, 16, 0},
#ifdef HAVE_NV12_10LE40
  /* Same 4-pixels-per-5-bytes packing as the DRM NV15 fourcc the
   * librga drm_utils table maps to this RGA format. */
  {GST_VIDEO_FORMAT_NV12_10LE40, RK_FORMAT_YCbCr_420_SP_10B, 0, TRUE, 64, 1},
#endif
#ifdef HAVE_NV16_10LE40
  {GST_VIDEO_FORMAT_NV16_10LE40, RK_FORMAT_YCbCr_422_SP_10B, 0, TRUE, 64, 0},
#endif
};

guint
gst_rga_formats_count (void)
{
  return G_N_ELEMENTS (gst_rga_formats_);
}

const struct gst_rga_format_entry *
gst_rga_format_at (guint index)
{
  if (index >= G_N_ELEMENTS (gst_rga_formats_))
    return NULL;
  return &gst_rga_formats_[index];
}

guint
gst_rga_format_index (GstVideoFormat format)
{
  guint i;

  for (i = 0; i < G_N_ELEMENTS (gst_rga_formats_); i++) {
    if (gst_rga_formats_[i].gst_format == format)
      return i;
  }
  return (guint) - 1;
}

gboolean
gst_rga_pitch_unsupported_at (guint index, gint width)
{
  GstVideoInfo info;

  if (index >= G_N_ELEMENTS (gst_rga_formats_) || width < 1)
    return FALSE;

  gst_video_info_set_format (&info, gst_rga_formats_[index].gst_format, width,
      1);

  return GST_VIDEO_INFO_PLANE_STRIDE (&info, 0) %
      gst_rga_formats_[index].walign != 0;
}

/* Capability probe.
 *
 * Which formats the RGA cores take differs per core generation and
 * per side of a job, and librga keeps that knowledge to itself: a job
 * on a format no core takes is refused when it is submitted, long
 * after the caps negotiation promised the format.  imcheck() runs the
 * validation improcess() starts with, without submitting anything, so
 * asking it about a format answers the capability question at caps
 * time.  The validation never looks at the buffer memory, so the
 * probe descriptors carry none.  On a multi-core device librga merges
 * the per-core format masks, which makes the answer "some core takes
 * the format on that side". */
#define GST_RGA_PROBE_SIZE 64

static IM_STATUS
gst_rga_probe (RgaSURF_FORMAT src_format, RgaSURF_FORMAT dst_format)
{
  rga_buffer_t src = { 0, };
  rga_buffer_t dst = { 0, };
  rga_buffer_t pat = { 0, };
  im_rect rect = { 0, 0, GST_RGA_PROBE_SIZE, GST_RGA_PROBE_SIZE };

  src.width = dst.width = GST_RGA_PROBE_SIZE;
  src.height = dst.height = GST_RGA_PROBE_SIZE;
  /* The size doubles as both strides: 64 units per row keep every
   * table format aligned for any row alignment librga asks for. */
  src.wstride = dst.wstride = GST_RGA_PROBE_SIZE;
  src.hstride = dst.hstride = GST_RGA_PROBE_SIZE;
  src.format = src_format;
  dst.format = dst_format;

  return imcheck_t (src, dst, pat, rect, rect, rect, 0);
}

/* Probe answers per table entry and side: 0 not probed yet, 1 a core
 * takes the format, -1 none does.  Each is written once under the
 * lock and read without it afterwards. */
static gint gst_rga_caps_answer[G_N_ELEMENTS (gst_rga_formats_)][2];
static GMutex gst_rga_caps_lock;

/* The control row of the probe: NV12 feeds and leaves every core
 * librga knows.  Any other answer means the probe itself is out of
 * order (no device, no permission, a librga speaking other status
 * codes), and then no answer may be trusted: every format stays.
 * Called under the lock. */
static gboolean
gst_rga_probe_usable (void)
{
  static gint usable;
  IM_STATUS status;

  if (!usable) {
    status = gst_rga_probe (RK_FORMAT_YCbCr_420_SP, RK_FORMAT_YCbCr_420_SP);
    usable = status > 0 ? 1 : -1;
    if (usable < 0)
      GST_WARNING ("RGA capability probe unusable (status %d), keeping "
          "every format", (gint) status);
  }

  return usable > 0;
}

/* Called under the lock. */
static gint
gst_rga_probe_answer (RgaSURF_FORMAT format, gboolean output)
{
  IM_STATUS status;

  /* Only IM_STATUS_NOT_SUPPORTED speaks about the cores: the probe
   * geometry satisfies every other rule the validation enforces, so
   * a different status has another cause and must not cost a working
   * board a format. */
  if (output)
    status = gst_rga_probe (RK_FORMAT_YCbCr_420_SP, format);
  else
    status = gst_rga_probe (format, RK_FORMAT_YCbCr_420_SP);

  return status == IM_STATUS_NOT_SUPPORTED ? -1 : 1;
}

gboolean
gst_rga_caps_supported_at (guint index, gboolean output)
{
  const struct gst_rga_format_entry *e;
  gint answer;

  if (index >= G_N_ELEMENTS (gst_rga_formats_))
    return FALSE;

  output = output != FALSE;
  answer = g_atomic_int_get (&gst_rga_caps_answer[index][output]);

  if (!answer) {
    g_mutex_lock (&gst_rga_caps_lock);

    GST_DEBUG_CATEGORY_INIT (gst_rga_util_debug, "rgautil", 0,
        "RGA conversion core");

    e = &gst_rga_formats_[index];
    answer = gst_rga_caps_answer[index][output];
    if (!answer) {
      answer = gst_rga_probe_usable ()?
          gst_rga_probe_answer (e->rga_format, output) : 1;
      g_atomic_int_set (&gst_rga_caps_answer[index][output], answer);
      if (answer < 0)
        GST_INFO ("no RGA core takes %s as %s",
            gst_video_format_to_string (e->gst_format),
            output ? "output" : "input");
    }

    g_mutex_unlock (&gst_rga_caps_lock);
  }

  return answer > 0;
}

void
gst_rga_info_apply_video_meta (GstVideoInfo * info, GstBuffer * buffer)
{
  GstVideoMeta *meta = gst_buffer_get_video_meta (buffer);
  guint i, n = GST_VIDEO_INFO_N_PLANES (info);

  if (!meta || meta->n_planes != n)
    return;

  for (i = 0; i < n; i++) {
    GST_VIDEO_INFO_PLANE_STRIDE (info, i) = meta->stride[i];
    GST_VIDEO_INFO_PLANE_OFFSET (info, i) = meta->offset[i];
  }
}

/* Size of the frame region the buffer must hold for the layout @info
 * describes: from the plane-0 offset to the end of the last plane.
 * Unlike GST_VIDEO_INFO_SIZE this follows the strides and offsets of
 * the applied video meta, so a padded layout copies its real extent
 * rather than the tight caps size. */
gsize
gst_rga_frame_size (guint index, GstVideoInfo * info)
{
  const struct gst_rga_format_entry *e = gst_rga_format_at (index);
  gint height = GST_VIDEO_INFO_HEIGHT (info);
  guint n, vshift, last;
  gint rows;

  if (!e || height < 1)
    return 0;

  n = GST_VIDEO_INFO_N_PLANES (info);
  vshift = e->uv_vshift;
  last = n - 1;
  rows = (height + (1 << vshift) - 1) >> vshift;

  return GST_VIDEO_INFO_PLANE_OFFSET (info, last) +
      (gsize) GST_VIDEO_INFO_PLANE_STRIDE (info, last) * rows;
}

/* The RGA driver mishandles raster reads whose plane-0 user address is
 * not 16-byte aligned (measured on rk3588, RGA3 raster core: a 10-bit
 * base at %16==8 reads as garbage, and an 8-bit or RGB base at %16==8
 * starts the read byte stream eight bytes late, so every converted row
 * opens with the previous row's tail and the plane lead-in stays
 * unwritten), and gstreamer system-memory buffers routinely carry such
 * addresses.  Dma-buf input does not hit this: its mapping is
 * page-aligned. */
gboolean
gst_rga_read_aligned (void *vir_addr, GstVideoInfo * info)
{
  return (((guintptr) vir_addr + GST_VIDEO_INFO_PLANE_OFFSET (info, 0)) &
      0xf) == 0;
}

void *
gst_rga_align_read (guint index, void *vir_addr, GstVideoInfo * info,
    GstRgaScratch * scratch)
{
  gsize offset, size;
  guint p;

  if (gst_rga_read_aligned (vir_addr, info))
    return vir_addr;

  offset = GST_VIDEO_INFO_PLANE_OFFSET (info, 0);
  size = gst_rga_frame_size (index, info);

  /* Rebase the copy at the scratch base instead of preserving the
   * plane-0 offset: an offset that is itself misaligned would keep the
   * RGA read misaligned, which is exactly what this copy works around. */
  if (scratch->size < size - offset) {
    guint8 *mem = g_malloc (size - offset + 64);

    g_free (scratch->mem);
    scratch->mem = mem;
    scratch->data = (guint8 *) (((guintptr) mem + 63) & ~(guintptr) 63);
    scratch->size = size - offset;
  }

  memcpy (scratch->data, (guint8 *) vir_addr + offset, size - offset);
  for (p = 0; p < GST_VIDEO_MAX_PLANES; p++)
    if (info->offset[p] >= offset)
      info->offset[p] -= offset;

  return scratch->data;
}

void
gst_rga_scratch_clear (GstRgaScratch * scratch)
{
  g_clear_pointer (&scratch->mem, g_free);
  scratch->data = NULL;
  scratch->size = 0;
}

rga_buffer_t
gst_rga_wrap_info_vs (guint index, gint fd, void *vir_addr,
    GstVideoInfo * info, gint vstride_override)
{
  const struct gst_rga_format_entry *e = gst_rga_format_at (index);
  guint width = GST_VIDEO_INFO_WIDTH (info);
  guint height = GST_VIDEO_INFO_HEIGHT (info);
  gint stride = GST_VIDEO_INFO_PLANE_STRIDE (info, 0);
  gsize offset = GST_VIDEO_INFO_PLANE_OFFSET (info, 0);
  guint hstride, vstride;

  if (!e || width < 1 || height < 1)
    return (rga_buffer_t) {
    0};

  /* hstride is in pixels; the packed 10-bit formats pass the plane-0
   * byte stride directly as the RGA wstride (byte-unit, see the
   * format table). */
  if (e->pixel_stride > 0)
    hstride = stride / e->pixel_stride;
  else
    hstride = stride;

  if (stride <= 0)
    return (rga_buffer_t) {
    0};

  if (e->walign > 1 && (e->pixel_stride > 0 ? stride : hstride) % e->walign)
    return (rga_buffer_t) {
    0};

  if (vstride_override > 0)
    vstride = vstride_override;
  else if (GST_VIDEO_INFO_N_PLANES (info) > 1 &&
      GST_VIDEO_INFO_PLANE_OFFSET (info, 1) > offset)
    vstride = (GST_VIDEO_INFO_PLANE_OFFSET (info, 1) - offset) / stride;
  else
    vstride = height;

  /* RGA requires yuv image rects to be 2-aligned. */
  if (e->is_yuv && (width % 2 || height % 2 || hstride % 2 || vstride % 2))
    return (rga_buffer_t) {
    0};

  if (fd >= 0)
    return wrapbuffer_fd_t (fd, width, height, hstride, vstride, e->rga_format);

  if (vir_addr)
    return wrapbuffer_virtualaddr_t ((guint8 *) vir_addr + offset, width,
        height, hstride, vstride, e->rga_format);

  return (rga_buffer_t) {
  0};
}

rga_buffer_t
gst_rga_wrap_info (guint index, gint fd, void *vir_addr, GstVideoInfo * info)
{
  return gst_rga_wrap_info_vs (index, fd, vir_addr, info, 0);
}

IM_STATUS
gst_rga_process (rga_buffer_t * src, rga_buffer_t * dst,
    im_rect * srect, im_rect * drect, gint usage)
{
  im_rect zero = { 0, };
  im_rect prect = { 0, };

  if (!srect)
    srect = &zero;
  if (!drect)
    drect = &zero;

  rga_buffer_t pat = { 0 };

  return improcess (*src, *dst, pat, *srect, *drect, prect, usage | IM_SYNC);
}
