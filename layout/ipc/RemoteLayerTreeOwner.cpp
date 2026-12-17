/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "RemoteLayerTreeOwner.h"

#include "base/basictypes.h"
#include "mozilla/PresShell.h"
#include "mozilla/dom/BrowserParent.h"
#include "mozilla/dom/CanonicalBrowsingContext.h"
#include "mozilla/dom/ContentParent.h"
#include "mozilla/dom/EffectsInfo.h"
#include "mozilla/dom/WindowGlobalParent.h"
#include "mozilla/gfx/GPUProcessManager.h"
#include "mozilla/layers/CompositorBridgeChild.h"
#include "mozilla/layers/CompositorBridgeParent.h"
#include "mozilla/layers/LayerTreeLog.h"
#include "mozilla/layers/WebRenderScrollData.h"
#include "mozilla/webrender/WebRenderAPI.h"
#include "nsContentUtils.h"
#include "nsFrameLoader.h"
#include "nsIWidget.h"
#include "nsStyleStructInlines.h"
#include "nsSubDocumentFrame.h"

using namespace mozilla::dom;
using namespace mozilla::gfx;
using namespace mozilla::layers;

namespace mozilla {
namespace layout {

static RefPtr<nsIWidget> GetEmbeddingWidget(BrowserParent* aBrowserParent) {
  RefPtr<Element> element =
      aBrowserParent ? aBrowserParent->GetOwnerElement() : nullptr;
  if (!element) {
    return nullptr;
  }

  // GetWindowRenderer can create the compositor session or a fallback renderer.
  auto ensureRenderer = [](nsIWidget* aWidget) {
    return aWidget &&
           (aWidget->GetRemoteRenderer() || aWidget->GetWindowRenderer());
  };
  RefPtr<nsIWidget> widget = nsContentUtils::WidgetForContent(element);
  if (!ensureRenderer(widget)) {
    widget = nsContentUtils::WidgetForDocument(element->OwnerDoc());
    if (!ensureRenderer(widget)) {
      return nullptr;
    }
  }
  return widget;
}

struct WidgetCompositor {
  RefPtr<CompositorBridgeChild> mBridge;
  LayersId mRootId;
};

static WidgetCompositor GetWidgetCompositor(nsIWidget* aWidget) {
  auto* bridge = aWidget ? aWidget->GetRemoteRenderer() : nullptr;
  if (!bridge || !bridge->IPCOpen()) {
    return {};
  }
  return {bridge, aWidget->GetLayersId()};
}

RemoteLayerTreeOwner::RemoteLayerTreeOwner()
    : mLayersId{0}, mBrowserParent(nullptr), mInitialized(false) {}

RemoteLayerTreeOwner::~RemoteLayerTreeOwner() = default;

// The LayersId of the pipeline that embeds aBrowserParent: the parent
// document's LayersId if aBrowserParent is a nested remote frame, or the
// LayersId of the chrome window hosting it otherwise. The latter only exists
// once that window's widget has a CompositorSession.
static LayersId GetEmbedderLayersId(BrowserParent* aBrowserParent,
                                    LayersId aRootId) {
  if (WindowGlobalParent* embedderWindow =
          aBrowserParent->GetBrowsingContext()->GetParentWindowContext()) {
    if (BrowserParent* embedder = embedderWindow->GetBrowserParent()) {
      return embedder->GetLayersId();
    }
  }
  return aRootId;
}

bool RemoteLayerTreeOwner::Initialize(BrowserParent* aBrowserParent) {
  if (mInitialized || !aBrowserParent) {
    return false;
  }

  mBrowserParent = aBrowserParent;
  auto widget = GetEmbeddingWidget(mBrowserParent);
  auto [compositor, rootId] = GetWidgetCompositor(widget);
  mTabChildID = mBrowserParent->Manager()->ChildID();

  // Our remote frame will push layers updates to the compositor,
  // and we'll keep an indirect reference to that tree.
  GPUProcessManager* gpm = GPUProcessManager::Get();
  if (gpm->AllocateAndConnectLayerTreeId(
          compositor, mTabChildID, GetEmbedderLayersId(mBrowserParent, rootId),
          &mLayersId, &mCompositorOptions)) {
    mAttachedRootId = rootId;
  }
  LAYERTREE_LOG("Layer tree {:x} for content {} initialized, connected {}",
                mLayersId, mBrowserParent->Manager()->ChildID(),
                IsLayersConnected());

  mInitialized = true;
  return true;
}

void RemoteLayerTreeOwner::Destroy() {
  if (mLayersId.IsValid()) {
    LAYERTREE_LOG("Layer tree {:x} for content {} destroyed", mLayersId,
                  mBrowserParent ? mBrowserParent->Manager()->ChildID()
                                 : dom::ContentParentId());
    GPUProcessManager::Get()->UnmapLayerTreeId(mLayersId, mTabChildID);
  }

  mBrowserParent = nullptr;
  mAttachedRootId = LayersId{};
}

void RemoteLayerTreeOwner::EnsureLayersConnected(
    Maybe<CompositorOptions>& aCompositorOptions) {
  auto widget = GetEmbeddingWidget(mBrowserParent);
  auto [compositor, rootId] = GetWidgetCompositor(widget);
  if (compositor && compositor->SendNotifyChildRecreated(
                        mLayersId, GetEmbedderLayersId(mBrowserParent, rootId),
                        &mCompositorOptions)) {
    mAttachedRootId = rootId;
    aCompositorOptions = Some(mCompositorOptions);
  } else {
    mAttachedRootId = LayersId{};
    aCompositorOptions = Nothing();
  }
  LAYERTREE_LOG("Layer tree {:x} reconnected {}", mLayersId,
                IsLayersConnected());
}

bool RemoteLayerTreeOwner::AttachWindowRenderer() {
  auto widget = GetEmbeddingWidget(mBrowserParent);
  auto [compositor, rootId] = GetWidgetCompositor(widget);
  if (!compositor) {
    mAttachedRootId = LayersId{};
  } else if (rootId != mAttachedRootId) {
    LAYERTREE_LOG("Layer tree {:x} moving to another window", mLayersId);
    const bool sent = compositor->SendAdoptChild(
        mLayersId, GetEmbedderLayersId(mBrowserParent, rootId));
    mAttachedRootId = sent ? rootId : LayersId{};
  }

  return !!widget;
}

void RemoteLayerTreeOwner::OwnerContentChanged() {
  (void)AttachWindowRenderer();
}

}  // namespace layout
}  // namespace mozilla
