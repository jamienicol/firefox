/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* vim: set ts=8 sts=2 et sw=2 tw=80: */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef MOZILLA_LAYERS_AndroidImageReader
#define MOZILLA_LAYERS_AndroidImageReader

#include <deque>
#include <unordered_map>

#include "GLImages.h"
#include "ImageContainer.h"
#include "mozilla/Atomics.h"
#include "mozilla/Maybe.h"
#include "mozilla/Monitor.h"
#include "mozilla/RefPtr.h"
#include "mozilla/StaticPtr.h"
#include "mozilla/ThreadSafeWeakPtr.h"
#include "mozilla/TimeStamp.h"
#include "mozilla/UniquePtrExtensions.h"
#include "mozilla/gfx/2D.h"
#include "mozilla/gfx/Types.h"
#include "mozilla/java/GeckoSurfaceWrappers.h"
#include "mozilla/layers/LayersSurfaces.h"
#include "mozilla/layers/LayersTypes.h"
#include "nsISupportsImpl.h"

struct AHardwareBuffer;
struct AImage;
struct AImageReader;
struct AImageReader_ImageListener;
struct ANativeWindow;

namespace mozilla {

class TaskQueue;

namespace layers {

class AndroidImageConsumer;
class AndroidImageReader;

/**
 * Owns the native AImageReader and counts its acquired images. Acquired
 * images retain this core instead of the AndroidImageReader, so a reader's
 * cached image does not keep the reader alive. Frame notifications are
 * forwarded to the reader until it detaches.
 */
class AImageReaderCore final {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(AImageReaderCore)

  static already_AddRefed<AImageReaderCore> Create(int32_t aMaxImageCount,
                                                   AndroidImageReader* aOwner);

  AImageReader* GetAImageReader() const { return mAImageReader; }
  ANativeWindow* GetANativeWindow() const { return mNativeWindow; }
  int32_t AcquiredImageCount() const { return mAcquiredImageCount; }

  // Stop forwarding frame notifications. The owner calls this before it is
  // destroyed. A notification in progress completes first.
  void DetachOwner();

 private:
  friend class AndroidImageWrapper;

  AImageReaderCore(AImageReader* aAImageReader, ANativeWindow* aNativeWindow,
                   AndroidImageReader* aOwner);
  ~AImageReaderCore();

  static void OnImageAvailable(void* aContext, AImageReader* aReader);

  AImageReader* const mAImageReader;
  // Owned by mAImageReader.
  ANativeWindow* const mNativeWindow;
  Atomic<int32_t> mAcquiredImageCount{0};

  Mutex mOwnerMutex{"AImageReaderCore::mOwnerMutex"};
  AndroidImageReader* mOwner MOZ_GUARDED_BY(mOwnerMutex);
};

/**
 * Common codec-side API for a compositor-owned AndroidImageReader. The base
 * class holds the output Surface, manages frame callback registration, and
 * tracks the frame selected for display.
 * The local client forwards GPU decoder requests directly to the reader.
 * The remote client forwards RDD decoder requests through SurfaceAllocator.
 * Image acquisition and readback run in the compositor process.
 */
class AndroidImageReaderClient {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(AndroidImageReaderClient);
  static already_AddRefed<AndroidImageReaderClient> Create();
  virtual bool IsValid() const;
  java::sdk::Surface::LocalRef GetSurface() const;
  // Record the frame selected for display and request the reader's first
  // image.
  void OnFrameSelected(AndroidMediaCodecFrameId aFrameId);
  // Render the selected frame to the reader's Surface if its codec buffer has
  // not been released yet. Call before a flush releases the codec buffers so
  // the reader can still acquire the frame afterwards.
  void RenderSelectedFrame();
  void DiscardFrames();

  // Retire the producer when the decoder shuts down: stop the local reader's
  // requests, or release the remote Surface allocation. The reader keeps its
  // cached image for as long as display users hold the reader.
  virtual void Shutdown() = 0;

  void RegisterFrame(
      AndroidMediaCodecFrameId aFrameId,
      UniquePtr<SurfaceTextureImage::SetCurrentCallback> aCallback);
  void ForgetFrame(AndroidMediaCodecFrameId aFrameId);

  const GpuProcessAndroidImageReaderId mImageReaderId;

 protected:
  AndroidImageReaderClient(GpuProcessAndroidImageReaderId aId,
                           java::sdk::Surface::LocalRef aSurface);
  virtual ~AndroidImageReaderClient() = default;
  // Derived destructors unregister before releasing the reader or allocation.
  void UnregisterReader();

 private:
  virtual void RenderFirstFrame(AndroidMediaCodecFrameId aFrameId) = 0;
  const java::sdk::Surface::GlobalRef mOutputSurface;
  Mutex mSelectionMutex{"AndroidImageReaderClient::mSelectionMutex"};
  // Rejects delayed OnSetCurrent notifications for frames from before a
  // flush.
  AndroidMediaCodecFrameId mDiscardedThrough MOZ_GUARDED_BY(mSelectionMutex);
  Maybe<AndroidMediaCodecFrameId> mSelectedFrameId
      MOZ_GUARDED_BY(mSelectionMutex);
};

/**
 * Identifies a decoded frame and retains its codec-side ImageReader client.
 * OnSetCurrent selects the frame and requests the reader's first image.
 * Destruction asks the client to release the codec buffer without rendering
 * if its callback is unconsumed.
 */
class AndroidImageReaderImage final : public Image {
 public:
  AndroidImageReaderImage(AndroidImageReaderClient* aClient,
                          const gfx::IntSize& aSize, bool aHasAlpha);
  gfx::IntSize GetSize() const override { return mSize; }

  gl::OriginPos GetOriginPos() const { return gl::OriginPos::TopLeft; }

  already_AddRefed<gfx::SourceSurface> GetAsSourceSurface() override {
    return nullptr;
  }

  nsresult BuildSurfaceDescriptorBuffer(
      SurfaceDescriptorBuffer& aSdBuffer, BuildSdbFlags aFlags,
      const std::function<MemoryOrShmem(uint32_t)>& aAllocate) override;

  AndroidImageReaderImage* AsAndroidImageReaderImage() override { return this; }

  Maybe<SurfaceDescriptor> GetDesc() override;

  void OnSetCurrent() override;

  void RegisterSetCurrentCallback(
      UniquePtr<SurfaceTextureImage::SetCurrentCallback> aCallback) {
    mClient->RegisterFrame(mFrameId, std::move(aCallback));
  }

  const GpuProcessAndroidImageReaderId mImageReaderId;
  const AndroidMediaCodecFrameId mFrameId;
  const gfx::IntSize mSize;
  const bool mHasAlpha;

 private:
  virtual ~AndroidImageReaderImage();

  const RefPtr<AndroidImageReaderClient> mClient;
};

/**
 * A class wraps AHardwareBuffer and AImage. The class is used by
 * AndroidImageReader user to access them.
 */
class AndroidImageWrapper {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(AndroidImageWrapper);

  explicit AndroidImageWrapper(AImageReaderCore* aCore, AImage* aImage,
                               AHardwareBuffer* aHardwareBuffer,
                               const gfx::IntSize aSize,
                               const gfx::SurfaceFormat aFormat,
                               mozilla::UniqueFileHandle&& aWriteFenceFd,
                               const gfx::IntRect& aCropRect);

  // Wait on the current GL context before sampling this acquired image.
  bool WaitForWriteFence(gl::GLContext* aGL);
  // Requires a current EGL context. The caller must wait on the write fence
  // before sampling.
  bool BindToTexture(gl::GLContext* aGL, GLuint aTexture);

  bool ReadTexImage(gl::GLContext* aGL, gfx::DataSourceSurface* aSurface);
  already_AddRefed<gfx::DataSourceSurface> GetAsSurface(
      const gfx::IntSize& aSize, gfx::SurfaceFormat aFormat);

  // On failure the existing fence is preserved; the caller must complete
  // its GL reads before dropping its reference to this image.
  bool SetReadFenceFd(UniqueFileHandle&& aFenceFd);

  const AHardwareBuffer* mHardwareBuffer;
  const gfx::IntSize mSize;
  const gfx::IntRect mCropRect;
  const gfx::SurfaceFormat mFormat;

 protected:
  ~AndroidImageWrapper();

  Mutex mMutex;

  const RefPtr<AImageReaderCore> mCore;
  AImage* mImage;
  const mozilla::UniqueFileHandle mWriteFenceFd MOZ_GUARDED_BY(mMutex);
  mozilla::UniqueFileHandle mReadFenceFd MOZ_GUARDED_BY(mMutex);
};

/**
 * AndroidImageReader is a wrapper of AImageReader. It gets AImage, an opaque
 * type that allows direct application access to image data rendered into a
 * ANativeWindow. And it allows to get AHardwareBuffer from AImage.
 * AHardwareBuffer wraps android GraphicBuffer.
 */
class AndroidImageReader final
    : public SupportsThreadSafeWeakPtr<AndroidImageReader> {
 public:
  MOZ_DECLARE_REFCOUNTED_TYPENAME(AndroidImageReader)

  virtual ~AndroidImageReader();

  static already_AddRefed<AndroidImageReader> Create(
      GpuProcessAndroidImageReaderId aId = {});

  explicit AndroidImageReader(GpuProcessAndroidImageReaderId aId = {});
  // Entry points used by the compositor-side remote Surface allocator.
  // InitRemote is called once before the allocator publishes the reader
  // under its remote handle.
  void InitRemote(int64_t aHandle);
  void NotifyRemoteFrameReleaseFailed(AndroidMediaCodecFrameId aFrameId);
  void DisconnectRemote();

  // Stop requesting frames when the decoder shuts down. Frames the producer
  // already announced can still be acquired, and the cached image stays
  // available while display users hold this reader.
  void Shutdown();

  // Retain the requested frame before releasing the monitor.
  RefPtr<AndroidImageWrapper> AcquireImage(AndroidMediaCodecFrameId aFrameId);

  // Remote Canvas can use the last acquired image if the target is unavailable.
  RefPtr<AndroidImageWrapper> AcquireImageForCanvas(
      AndroidMediaCodecFrameId aFrameId);

  void MaybeRenderFirstFrame(AndroidMediaCodecFrameId aFrameId);

  ANativeWindow* GetANativeWindow();

  RefPtr<AndroidImageWrapper> GetCurrentImage();

  bool MaybeReleaseFrameToCodec(const AndroidMediaCodecFrameId aFrameId,
                                const bool aRender);

  bool MaybeReleaseFrameToCodec(const MonitorAutoLock& aProofOfLock,
                                const AndroidMediaCodecFrameId aFrameId,
                                const bool aRender) MOZ_REQUIRES(mMonitor);

  void NotifyFrameAvailable();

  // The producer announces each frame after queuing its buffer to this
  // reader's Surface, in queue order. Acquired images are paired with the
  // oldest announced frame.
  void NotifyFrameRendered(AndroidMediaCodecFrameId aFrameId);

  // Allow WebRender and Remote Canvas to hold different acquired images at
  // the same time.
  const int32_t mMaxImageCount = 2;
  const GpuProcessAndroidImageReaderId mImageReaderId;

 protected:
  enum class AcquireImageResult { Success, NoBufferAvailable, Failure };
  // Acquire the next image and pair it with the oldest rendered frame.
  AcquireImageResult AcquireRenderedImage() MOZ_REQUIRES(mMonitor);

  bool IsStopped() const MOZ_REQUIRES(mMonitor) {
    return mShuttingDown || IsRemoteDisconnected();
  }

  bool HasImageCapacity() const MOZ_REQUIRES(mMonitor) {
    return mCore->AcquiredImageCount() < mMaxImageCount;
  }

  bool Init();

  // Waits until a rendered frame is announced, the request is cleared, the
  // reader stops, or the deadline expires.
  void WaitForRenderedFrame(TimeStamp aDeadline) MOZ_REQUIRES(mMonitor);
  // Returns true if a frame-available notification arrived after
  // aFrameAvailableCount was read and the reader has not stopped.
  bool WaitForFrameAvailable(uint64_t aFrameAvailableCount, TimeStamp aDeadline)
      MOZ_REQUIRES(mMonitor);
  bool IsRequestedFrame(AndroidMediaCodecFrameId aFrameId) const
      MOZ_REQUIRES(mMonitor) {
    return mRequestedFrameId.isSome() && mRequestedFrameId.value() == aFrameId;
  }
  // The oldest rendered frame, or else the requested frame.
  Maybe<AndroidMediaCodecFrameId> OldestOutstandingFrame() const
      MOZ_REQUIRES(mMonitor);
  bool IsOldestOutstandingFrame(AndroidMediaCodecFrameId aFrameId) const
      MOZ_REQUIRES(mMonitor);
  void ClearOutstandingFrames() MOZ_REQUIRES(mMonitor);
  bool IsRemoteDisconnected() const MOZ_REQUIRES(mMonitor) {
    return mRemoteState.isSome() && mRemoteState->mDisconnected;
  }
  void StartRemoteFrameRequest() MOZ_REQUIRES(mMonitor);
  // Returns true if the deadline has expired and the reader was disconnected.
  bool HandleRemoteFrameNoBuffer() MOZ_REQUIRES(mMonitor);
  // Marks the remote reader as disconnected and transfers its cached image
  // to the caller. Release the image after unlocking mMonitor.
  RefPtr<AndroidImageWrapper> DisconnectRemoteLocked() MOZ_REQUIRES(mMonitor);
  void ExpireRemoteFrame() MOZ_REQUIRES(mMonitor);
  void ScheduleRemoteFrameTimeout() MOZ_REQUIRES(mMonitor);
  void OnRemoteFrameTimeout(AndroidMediaCodecFrameId aFrameId,
                            TimeStamp aDeadline);

  struct RemoteState {
    explicit RemoteState(int64_t aHandle) : mHandle(aHandle) {}

    const int64_t mHandle;
    TimeStamp mFrameDeadline;
    // Tracks whether a timeout task was posted for this request. Starting a
    // new request resets the flag. Older tasks are ignored if their frame ID
    // or deadline no longer matches.
    bool mFrameTimeoutScheduled = false;
    bool mDisconnected = false;
  };

  Monitor mMonitor;
  // Only remote readers have this state. Disconnection is terminal, so keep
  // the state with mDisconnected set for the rest of the reader's lifetime.
  Maybe<RemoteState> mRemoteState MOZ_GUARDED_BY(mMonitor);

  bool mRegistered = false;
  RefPtr<AImageReaderCore> mCore MOZ_GUARDED_BY(mMonitor);
  AndroidMediaCodecFrameId mCurrentFrameId MOZ_GUARDED_BY(mMonitor);
  RefPtr<AndroidImageWrapper> mCurrentImage MOZ_GUARDED_BY(mMonitor);
  // A frame this reader asked the producer to render, until the producer
  // announces it or reports that the release failed.
  Maybe<AndroidMediaCodecFrameId> mRequestedFrameId MOZ_GUARDED_BY(mMonitor);
  // Announced frames whose buffers have not been acquired, oldest first.
  std::deque<AndroidMediaCodecFrameId> mRenderedFrames MOZ_GUARDED_BY(mMonitor);
  uint64_t mFrameAvailableCount MOZ_GUARDED_BY(mMonitor) = 0;
  bool mIsPendingNextImage MOZ_GUARDED_BY(mMonitor) = false;
  bool mShuttingDown MOZ_GUARDED_BY(mMonitor) = false;

 private:
  enum class CachePolicy {
    // When all acquisition slots are in use, keep the cached image available
    // as a Remote Canvas fallback and stop this acquisition attempt.
    PreserveOnFull,
    // When all acquisition slots are in use, drop the reader's cached image
    // reference and continue only if a slot becomes available.
    EvictOnFull,
  };

  bool DoUpdateTexImage(const MonitorAutoLock& aProofOfLock,
                        AndroidMediaCodecFrameId aFrameId,
                        CachePolicy aCachePolicy) MOZ_REQUIRES(mMonitor);
};

/**
 * Manages AndroidImageReaders and AndroidImageConsumers in the compositing
 * process (GPU or parent), indexed by GpuProcessAndroidImageReaderId.
 */
class GpuProcessAndroidImageReaderMap final {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(GpuProcessAndroidImageReaderMap)

  static void Init();
  static void Shutdown();

  GpuProcessAndroidImageReaderMap();

  // Keep the map alive for callers that overlap Shutdown().
  static RefPtr<GpuProcessAndroidImageReaderMap> Get();

  void Register(AndroidImageReader* aImageReader);
  void Unregister(GpuProcessAndroidImageReaderId aImageReaderId);

  RefPtr<AndroidImageReader> GetImageReader(
      GpuProcessAndroidImageReaderId aImageReaderId);
  bool MaybeReleaseFrameToCodec(
      const GpuProcessAndroidImageReaderId aImageReaderId,
      const AndroidMediaCodecFrameId aFrameId, const bool aRender);

  RefPtr<AndroidImageConsumer> GetImageConsumer(
      const GpuProcessAndroidImageReaderId aImageReaderId, gl::GLContext* aGL);

  void UnregisterImageConsumer(GpuProcessAndroidImageReaderId aImageReaderId);

 private:
  friend class AndroidImageReader;

  ~GpuProcessAndroidImageReaderMap();

  struct ImageReaderHolder {
    explicit ImageReaderHolder(AndroidImageReader* aImageReader);
    ~ImageReaderHolder();

    ThreadSafeWeakPtr<AndroidImageReader> mImageReader;
    AndroidImageConsumer* mImageConsumer = nullptr;
  };

  const RefPtr<TaskQueue> mRemoteFrameTimeoutQueue;
  Monitor mMonitor;
  std::unordered_map<GpuProcessAndroidImageReaderId,
                     UniquePtr<ImageReaderHolder>,
                     GpuProcessAndroidImageReaderId::HashFn>
      mImageReaders MOZ_GUARDED_BY(mMonitor);
};

}  // namespace layers
}  // namespace mozilla

#endif
