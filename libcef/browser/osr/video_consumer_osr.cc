// Copyright (c) 2015 GitHub, Inc.
// Use of this source code is governed by the MIT license that can be
// found in the LICENSE file.

#include "cef/libcef/browser/osr/video_consumer_osr.h"

#include <atomic>
#include <type_traits>
#include <utility>

#include "base/functional/bind.h"
#include "base/location.h"
#include "base/memory/ref_counted.h"
#include "base/task/sequenced_task_runner.h"
#include "cef/libcef/browser/osr/accelerated_frame_lease_state.h"
#include "cef/libcef/browser/osr/render_widget_host_view_osr.h"
#include "media/base/video_frame_metadata.h"
#include "media/capture/mojom/video_capture_buffer.mojom.h"
#include "media/capture/mojom/video_capture_types.mojom.h"
#include "ui/gfx/skbitmap_operations.h"

class CefAcceleratedFrameLeaseAdmission
    : public base::RefCountedThreadSafe<CefAcceleratedFrameLeaseAdmission> {
 public:
  static constexpr int kMaximumOutstandingFrames = 3;

  CefAcceleratedFrameLeaseAdmission()
      : state_(kMaximumOutstandingFrames) {}

  bool TryAcquire() { return state_.TryAcquire(); }

  // Do not name this Release(). That would hide
  // base::RefCountedThreadSafe::Release() and cause scoped_refptr destruction
  // to release a frame slot instead of this object's reference count.
  void ReleaseLeaseSlot() { CHECK(state_.Release()); }

  void StopAccepting() { state_.StopAccepting(); }

 private:
  friend class base::RefCountedThreadSafe<CefAcceleratedFrameLeaseAdmission>;
  ~CefAcceleratedFrameLeaseAdmission() = default;

  CefAcceleratedFrameLeaseAdmissionState state_;
};

using CefAcceleratedFrameLeaseAdmissionRefCountBase =
    base::RefCountedThreadSafe<CefAcceleratedFrameLeaseAdmission>;
static_assert(std::is_same_v<
              decltype(&CefAcceleratedFrameLeaseAdmission::Release),
              void (CefAcceleratedFrameLeaseAdmissionRefCountBase::*)() const>);

namespace {

// Helper to always call Done() at the end of OnFrameCaptured().
class ScopedVideoFrameDone {
 public:
  explicit ScopedVideoFrameDone(
      mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
          callbacks)
      : callbacks_(std::move(callbacks)) {}
  ~ScopedVideoFrameDone() { callbacks_->Done(); }

 private:
  mojo::Remote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks> callbacks_;
};

void ReleaseVideoFrameOnSequence(
    media::mojom::VideoBufferHandlePtr data,
    mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
        callbacks,
    scoped_refptr<CefAcceleratedFrameLeaseAdmission> admission) {
  // Keep the cloned platform handle alive until the pool release notification
  // has been sent. Closing the pipe also releases the self-owned Viz receiver,
  // but call Done() explicitly so normal completion is observable.
  mojo::Remote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks> remote(
      std::move(callbacks));
  remote->Done();
  admission->ReleaseLeaseSlot();
}

class VideoFrameReleaser {
 public:
  VideoFrameReleaser(
      scoped_refptr<base::SequencedTaskRunner> task_runner,
      media::mojom::VideoBufferHandlePtr data,
      mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
          callbacks,
      scoped_refptr<CefAcceleratedFrameLeaseAdmission> admission)
      : task_runner_(std::move(task_runner)),
        data_(std::move(data)),
        callbacks_(std::move(callbacks)),
        admission_(std::move(admission)) {}

  VideoFrameReleaser(VideoFrameReleaser&&) = default;
  VideoFrameReleaser& operator=(VideoFrameReleaser&&) = default;

  void Run() && {
    if (task_runner_->RunsTasksInCurrentSequence()) {
      ReleaseVideoFrameOnSequence(std::move(data_), std::move(callbacks_),
                                  std::move(admission_));
      return;
    }

    auto admission = admission_;
    if (!task_runner_->PostTask(
            FROM_HERE,
            base::BindOnce(&ReleaseVideoFrameOnSequence, std::move(data_),
                           std::move(callbacks_), std::move(admission_)))) {
      // The pending remote closes when the rejected task is destroyed, which
      // releases Viz's self-owned delivery receiver.
      admission->ReleaseLeaseSlot();
    }
  }

 private:
  scoped_refptr<base::SequencedTaskRunner> task_runner_;
  media::mojom::VideoBufferHandlePtr data_;
  mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
      callbacks_;
  scoped_refptr<CefAcceleratedFrameLeaseAdmission> admission_;
};

class CefAcceleratedFrameImpl final : public CefAcceleratedFrame {
 public:
  CefAcceleratedFrameImpl(
      uint64_t frame_id,
      media::mojom::VideoBufferHandlePtr data,
      mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
          callbacks,
      scoped_refptr<CefAcceleratedFrameLeaseAdmission> admission)
      : frame_id_(frame_id),
        state_(VideoFrameReleaser(
            base::SequencedTaskRunner::GetCurrentDefault(), std::move(data),
            std::move(callbacks), std::move(admission))) {}

  uint64_t GetFrameId() override { return frame_id_; }

  void ReleaseFrame() override { state_.Release(); }

 private:
  ~CefAcceleratedFrameImpl() override { state_.Release(); }

  const uint64_t frame_id_;
  CefAcceleratedFrameLeaseState<VideoFrameReleaser> state_;

  IMPLEMENT_REFCOUNTING(CefAcceleratedFrameImpl);
};

std::atomic<uint64_t> g_next_accelerated_frame_id{1};

}  // namespace

CefVideoConsumerOSR::CefVideoConsumerOSR(CefRenderWidgetHostViewOSR* view,
                                         bool use_shared_texture)
    : use_shared_texture_(use_shared_texture),
      view_(view),
      video_capturer_(view->CreateVideoCapturer()),
      frame_lease_admission_(
          base::MakeRefCounted<CefAcceleratedFrameLeaseAdmission>()) {
  video_capturer_->SetFormat(media::PIXEL_FORMAT_ARGB);
  video_capturer_->SetAnimationFpsLockIn(false, 0.0);

  // Always use the highest resolution within constraints that doesn't exceed
  // the source size.
  video_capturer_->SetAutoThrottlingEnabled(false);
  video_capturer_->SetMinSizeChangePeriod(base::TimeDelta());

  SizeChanged(view_->SizeInPixels());
  SetActive(true);
}

CefVideoConsumerOSR::~CefVideoConsumerOSR() {
  frame_lease_admission_->StopAccepting();
}

void CefVideoConsumerOSR::SetActive(bool active) {
  capturer_active_ = active;
  if (active) {
    video_capturer_->Start(
        this,
        use_shared_texture_
            ? viz::mojom::BufferFormatPreference::kPreferMappableSharedImage
            : viz::mojom::BufferFormatPreference::kDefault);
  } else {
    video_capturer_->Stop();
  }
}

void CefVideoConsumerOSR::SetFrameRate(base::TimeDelta frame_rate) {
  frame_rate_ = frame_rate;
  video_capturer_->SetMinCapturePeriod(frame_rate);
}

void CefVideoConsumerOSR::SizeChanged(const gfx::Size& size_in_pixels) {
  if (size_in_pixels_ == size_in_pixels) {
    return;
  }
  size_in_pixels_ = size_in_pixels;

  // Capture resolution will be held constant.
  video_capturer_->SetResolutionConstraints(size_in_pixels, size_in_pixels,
                                            true /* use_fixed_aspect_ratio */);
  pending_size_in_pixels_ = size_in_pixels;

  // Debounce recreates so rapid resize churn settles before minting a fresh
  // capturer (and thus a fresh frame pool).
  size_settle_timer_.Start(
      FROM_HERE, base::Milliseconds(150),
      base::BindOnce(&CefVideoConsumerOSR::RecreateCapturer,
                     base::Unretained(this)));
}

// Resize churn can leave pooled mappable shared-image frames whose layout
// stride mismatches the IOSurface pitch. Recreating the capturer is the only
// way to guarantee a fresh pool (and thus avoid full-frame diagonal shear on
// the consumer).
void CefVideoConsumerOSR::RecreateCapturer() {
  ++capturer_generation_;
  if (capturer_active_) {
    video_capturer_->Stop();
  }
  video_capturer_ = view_->CreateVideoCapturer();
  ApplyCapturerConfig();
  if (capturer_active_) {
    video_capturer_->Start(
        this,
        use_shared_texture_
            ? viz::mojom::BufferFormatPreference::kPreferMappableSharedImage
            : viz::mojom::BufferFormatPreference::kDefault);
    video_capturer_->RequestRefreshFrame();
  }
}

void CefVideoConsumerOSR::ApplyCapturerConfig() {
  video_capturer_->SetFormat(media::PIXEL_FORMAT_ARGB);
  video_capturer_->SetAnimationFpsLockIn(false, 0.0);
  video_capturer_->SetAutoThrottlingEnabled(false);
  video_capturer_->SetMinSizeChangePeriod(base::TimeDelta());
  if (!frame_rate_.is_zero()) {
    video_capturer_->SetMinCapturePeriod(frame_rate_);
  }
  video_capturer_->SetResolutionConstraints(size_in_pixels_, size_in_pixels_,
                                            true /* use_fixed_aspect_ratio */);
}

void CefVideoConsumerOSR::RequestRefreshFrame(
    const std::optional<gfx::Rect>& bounds_in_pixels) {
  bounds_in_pixels_ = bounds_in_pixels;
  video_capturer_->RequestRefreshFrame();
}

// Frame size values are as follows:
//   info->coded_size = Width and height of the video frame. Not all pixels in
//   this region are valid.
//   info->visible_rect = Region of coded_size that contains image data, also
//   known as the clean aperture.
//   content_rect = Region of the frame that contains the captured content, with
//   the rest of the frame having been letterboxed to adhere to resolution
//   constraints.
void CefVideoConsumerOSR::OnFrameCaptured(
    media::mojom::VideoBufferHandlePtr data,
    media::mojom::VideoFrameInfoPtr info,
    const gfx::Rect& content_rect,
    mojo::PendingRemote<viz::mojom::FrameSinkVideoConsumerFrameCallbacks>
        callbacks) {
  media::VideoFrameMetadata metadata = info->metadata;
  gfx::Rect damage_rect;

  if (bounds_in_pixels_) {
    // Use the bounds passed to RequestRefreshFrame().
    damage_rect = gfx::Rect(info->coded_size);
    damage_rect.Intersect(*bounds_in_pixels_);
    bounds_in_pixels_ = std::nullopt;
  } else {
    // Retrieve the rectangular region of the frame that has changed since the
    // frame with the directly preceding CAPTURE_COUNTER. If that frame was not
    // received, typically because it was dropped during transport from the
    // producer, clients must assume that the entire frame has changed.
    // This rectangle is relative to the full frame data, i.e. [0, 0,
    // coded_size.width(), coded_size.height()]. It does not have to be
    // fully contained within visible_rect.
    if (metadata.capture_update_rect) {
      damage_rect = *metadata.capture_update_rect;
    }
    if (damage_rect.IsEmpty()) {
      damage_rect = gfx::Rect(info->coded_size);
    }
  }

  // If it is GPU Texture OSR.
  if (use_shared_texture_) {
    CHECK(data->is_gpu_memory_buffer_handle() &&
          (info->pixel_format == media::PIXEL_FORMAT_ARGB ||
           info->pixel_format == media::PIXEL_FORMAT_ABGR));

    // The info->pixel_format will tell if the texture is RGBA or BGRA
    // On Linux, X11 lacks support for RGBA_8888 so it might be BGRA.
    // On Windows and macOS, it should always be RGBA.
    auto pixel_format = info->pixel_format == media::PIXEL_FORMAT_ABGR
                            ? CEF_COLOR_TYPE_RGBA_8888
                            : CEF_COLOR_TYPE_BGRA_8888;

    // Build extra common info.
    cef_accelerated_paint_info_common_t extra = {
        sizeof(cef_accelerated_paint_info_common_t)};
    extra.timestamp = info->timestamp.InMicroseconds();
    extra.coded_size = {info->coded_size.width(), info->coded_size.height()};
    extra.visible_rect = {info->visible_rect.x(), info->visible_rect.y(),
                          info->visible_rect.width(),
                          info->visible_rect.height()};
    extra.content_rect = {content_rect.x(), content_rect.y(),
                          content_rect.width(), content_rect.height()};
    extra.timestamp = info->timestamp.InMicroseconds();

    extra.has_capture_counter = info->metadata.capture_counter.has_value();
    extra.has_capture_update_rect =
        info->metadata.capture_update_rect.has_value();
    extra.has_region_capture_rect =
        info->metadata.region_capture_rect.has_value();
    extra.has_source_size = info->metadata.source_size.has_value();

    extra.capture_counter = info->metadata.capture_counter.value_or(0);
    if (extra.has_capture_update_rect) {
      auto rect = info->metadata.capture_update_rect.value();
      extra.capture_update_rect = {rect.x(), rect.y(), rect.width(),
                                   rect.height()};
    }
    if (extra.has_region_capture_rect) {
      auto rect = info->metadata.region_capture_rect.value();
      extra.region_capture_rect = {rect.x(), rect.y(), rect.width(),
                                   rect.height()};
    }
    if (extra.has_source_size) {
      auto size = info->metadata.source_size.value();
      extra.source_size = {size.width(), size.height()};
    }

    const auto deliver_frame = [&](const CefAcceleratedPaintInfo& paint_info) {
      if (!frame_lease_admission_->TryAcquire()) {
        ScopedVideoFrameDone scoped_done(std::move(callbacks));
        view_->OnAcceleratedPaint(damage_rect, info->coded_size, paint_info,
                                  nullptr);
        return;
      }

      CefRefPtr<CefAcceleratedFrame> frame = new CefAcceleratedFrameImpl(
          g_next_accelerated_frame_id.fetch_add(1, std::memory_order_relaxed),
          std::move(data), std::move(callbacks), frame_lease_admission_);
      if (!view_->OnAcceleratedPaint(damage_rect, info->coded_size, paint_info,
                                     frame)) {
        frame->ReleaseFrame();
      }
    };

#if BUILDFLAG(IS_WIN)
    auto& gmb_handle = data->get_gpu_memory_buffer_handle();
    cef_accelerated_paint_info_t paint_info = {
        sizeof(cef_accelerated_paint_info_t)};
    paint_info.extra = extra;
    paint_info.shared_texture_handle = gmb_handle.dxgi_handle().buffer_handle();
    paint_info.format = pixel_format;
    deliver_frame(paint_info);
#elif BUILDFLAG(IS_APPLE)
    auto& gmb_handle = data->get_gpu_memory_buffer_handle();
    cef_accelerated_paint_info_t paint_info = {
        sizeof(cef_accelerated_paint_info_t)};
    paint_info.extra = extra;
    paint_info.shared_texture_io_surface = gmb_handle.io_surface().get();
    paint_info.format = pixel_format;
    deliver_frame(paint_info);
#elif BUILDFLAG(IS_LINUX)
    auto& gmb_handle = data->get_gpu_memory_buffer_handle();
    auto& native_pixmap = gmb_handle.native_pixmap_handle();
    CHECK(native_pixmap.planes.size() <= kAcceleratedPaintMaxPlanes);

    cef_accelerated_paint_info_t paint_info = {
        sizeof(cef_accelerated_paint_info_t)};
    paint_info.extra = extra;
    paint_info.plane_count = native_pixmap.planes.size();
    paint_info.modifier = native_pixmap.modifier;
    paint_info.format = pixel_format;

    auto cef_plain_index = 0;
    for (const auto& plane : native_pixmap.planes) {
      cef_accelerated_paint_native_pixmap_plane_t cef_plane;
      cef_plane.stride = plane.stride;
      cef_plane.offset = plane.offset;
      cef_plane.size = plane.size;
      cef_plane.fd = plane.fd.get();
      paint_info.planes[cef_plain_index++] = cef_plane;
    }
    deliver_frame(paint_info);
#endif
    return;
  }

  // If it is CPU bitmap OSR.
  ScopedVideoFrameDone scoped_done(std::move(callbacks));
  if (info->pixel_format != media::PIXEL_FORMAT_ARGB) {
    DLOG(ERROR) << "Unsupported pixel format " << info->pixel_format;
    return;
  }

  CHECK(data->is_read_only_shmem_region());
  base::ReadOnlySharedMemoryRegion& shmem_region =
      data->get_read_only_shmem_region();

  // The |data| parameter is not nullable and mojo type mapping for
  // `base::ReadOnlySharedMemoryRegion` defines that nullable version of it is
  // the same type, with null check being equivalent to IsValid() check. Given
  // the above, we should never be able to receive a read only shmem region that
  // is not valid - mojo will enforce it for us.
  DCHECK(shmem_region.IsValid());

  base::ReadOnlySharedMemoryMapping mapping = shmem_region.Map();
  if (!mapping.IsValid()) {
    DLOG(ERROR) << "Shared memory mapping failed.";
    return;
  }
  if (mapping.size() <
      media::VideoFrame::AllocationSize(info->pixel_format, info->coded_size)) {
    DLOG(ERROR) << "Shared memory size was less than expected.";
    return;
  }

  // The SkBitmap's pixels will be marked as immutable, but the installPixels()
  // API requires a non-const pointer. So, cast away the const.
  void* const pixels = const_cast<void*>(mapping.memory());

  view_->OnPaint(damage_rect, info->coded_size, pixels);
}
