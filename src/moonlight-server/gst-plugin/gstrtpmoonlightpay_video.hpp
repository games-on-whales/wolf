#pragma once

#include <gst/base/gstbasetransform.h>
#include <memory>

G_BEGIN_DECLS

#define gst_TYPE_rtp_moonlight_pay_video (gst_rtp_moonlight_pay_video_get_type())
#define gst_rtp_moonlight_pay_video(obj)                                                                               \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), gst_TYPE_rtp_moonlight_pay_video, gst_rtp_moonlight_pay_video))
#define gst_rtp_moonlight_pay_video_CLASS(klass)                                                                       \
  (G_TYPE_CHECK_CLASS_CAST((klass), gst_TYPE_rtp_moonlight_pay_video, gst_rtp_moonlight_pay_videoClass))
#define gst_IS_rtp_moonlight_pay_video(obj) (G_TYPE_CHECK_INSTANCE_TYPE((obj), gst_TYPE_rtp_moonlight_pay_video))
#define gst_IS_rtp_moonlight_pay_video_CLASS(obj) (G_TYPE_CHECK_CLASS_TYPE((klass), gst_TYPE_rtp_moonlight_pay_video))

typedef struct _gst_rtp_moonlight_pay_video gst_rtp_moonlight_pay_video;
typedef struct _gst_rtp_moonlight_pay_videoClass gst_rtp_moonlight_pay_videoClass;

struct _gst_rtp_moonlight_pay_video {
  GstBaseTransform base_rtpmoonlightpay_video;

  int payload_size;
  bool add_padding;

  int fec_percentage;
  int min_required_fec_packets;

  u_int32_t cur_seq_number;
  u_int32_t frame_num;
};

struct _gst_rtp_moonlight_pay_videoClass {
  GstBaseTransformClass base_rtpmoonlightpay_video_class;
};

GType gst_rtp_moonlight_pay_video_get_type(void);

G_END_DECLS

namespace gst_moonlight_video {

/**
 * Reference of the GstReferenceTimestampMeta that carries the time a frame left the video producer
 * (waylanddisplaysrc), read on the system clock. Unlike the PTS it crosses interpipe unchanged,
 * whatever the interpipesrc stream-sync, so the payloader can time the whole host pipeline.
 */
inline GstCaps *frame_produced_reference() {
  static GstCaps *reference = gst_caps_new_empty_simple("timestamp/x-wolf-frame-produced");
  return reference;
}

inline GstClockTime system_clock_now() {
  static GstClock *clock = gst_system_clock_obtain();
  return gst_clock_get_time(clock);
}

/**
 * Buffer probe for the video producer's source pad: stamps each frame with the time it was produced.
 */
inline GstPadProbeReturn stamp_frame_produced(GstPad * /* pad */, GstPadProbeInfo *info, gpointer /* data */) {
  auto buffer = gst_buffer_make_writable(GST_PAD_PROBE_INFO_BUFFER(info));
  gst_buffer_add_reference_timestamp_meta(buffer, frame_produced_reference(), system_clock_now(), GST_CLOCK_TIME_NONE);
  GST_PAD_PROBE_INFO_DATA(info) = buffer;
  return GST_PAD_PROBE_OK;
}

/**
 * The time the frame was produced, as stamped by stamp_frame_produced(), or GST_CLOCK_TIME_NONE.
 */
inline GstClockTime frame_produced_time(GstBuffer *buffer) {
  auto meta = gst_buffer_get_reference_timestamp_meta(buffer, frame_produced_reference());
  return meta ? meta->timestamp : GST_CLOCK_TIME_NONE;
}

} // namespace gst_moonlight_video
