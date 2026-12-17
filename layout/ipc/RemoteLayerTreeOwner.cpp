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
#include "mozilla/layers/CompositorTypes.h"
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

RemoteLayerTreeOwner::RemoteLayerTreeOwner()
    : mLayersId{0},
      mBrowserParent(nullptr),
      mInitialized(false),
      mLayersConnected(false) {}

RemoteLayerTreeOwner::~RemoteLayerTreeOwner() = default;

// The LayersId of the pipeline that embeds aBrowserParent: the parent
// document's LayersId if aBrowserParent is a nested remote frame, or the
// LayersId of the chrome window hosting it otherwise. The latter only exists
// once that window's widget has a CompositorSession, so callers must have
// created its compositor session first.
static LayersId GetEmbedderLayersId(BrowserParent* aBrowserParent) {
  if (WindowGlobalParent* embedderWindow =
          aBrowserParent->GetBrowsingContext()->GetParentWindowContext()) {
    if (BrowserParent* embedder = embedderWindow->GetBrowserParent()) {
      return embedder->GetLayersId();
    }
  }
  if (RefPtr<nsIWidget> widget = aBrowserParent->GetWidget()) {
    return widget->GetLayersId();
  }
  return LayersId{};
}

bool RemoteLayerTreeOwner::Initialize(BrowserParent* aBrowserParent) {
  if (mInitialized || !aBrowserParent) {
    return false;
  }

  mBrowserParent = aBrowserParent;
  RefPtr<nsIWidget> widget = mBrowserParent->GetWidget();
  RefPtr<CompositorBridgeChild> compositor =
      widget ? widget->EnsureCompositorBridge() : nullptr;
  mTabChildID = mBrowserParent->Manager()->ChildID();

  // Our remote frame will push layers updates to the compositor,
  // and we'll keep an indirect reference to that tree.
  GPUProcessManager* gpm = GPUProcessManager::Get();
  mLayersConnected = gpm->AllocateAndConnectLayerTreeId(
      compositor, mTabChildID, GetEmbedderLayersId(mBrowserParent), &mLayersId,
      &mCompositorOptions);
  if (mLayersConnected) {
    mCompositorBridge = std::move(compositor);
  }
  LAYERTREE_LOG("Layer tree {:x} for content {} initialized, connected {}",
                mLayersId, mBrowserParent->Manager()->ChildID(),
                mLayersConnected);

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
  mCompositorBridge = nullptr;
}

void RemoteLayerTreeOwner::EnsureLayersConnected(
    Maybe<CompositorOptions>& aCompositorOptions) {
  RefPtr<nsIWidget> widget = mBrowserParent->GetWidget();
  mCompositorBridge = widget ? widget->EnsureCompositorBridge() : nullptr;
  if (!mCompositorBridge) {
    mLayersConnected = false;
    aCompositorOptions = Nothing();
    return;
  }

  mLayersConnected = mCompositorBridge->SendNotifyChildRecreated(
      mLayersId, GetEmbedderLayersId(mBrowserParent), &mCompositorOptions);
  LAYERTREE_LOG("Layer tree {:x} reconnected {}", mLayersId, mLayersConnected);
  if (mLayersConnected) {
    aCompositorOptions = Some(mCompositorOptions);
  } else {
    mCompositorBridge = nullptr;
    aCompositorOptions = Nothing();
  }
}

bool RemoteLayerTreeOwner::AttachWindowRenderer() {
  RefPtr<nsIWidget> widget;
  if (mBrowserParent) {
    widget = mBrowserParent->GetWidget();
  }
  RefPtr<CompositorBridgeChild> bridge =
      widget ? widget->EnsureCompositorBridge() : nullptr;
  if (bridge && bridge != mCompositorBridge) {
    LAYERTREE_LOG("Layer tree {:x} moving to another window", mLayersId);
    mLayersConnected =
        bridge->SendAdoptChild(mLayersId, GetEmbedderLayersId(mBrowserParent));
  }
  mCompositorBridge = std::move(bridge);
  return mCompositorBridge || (widget && widget->HasWindowRenderer());
}

void RemoteLayerTreeOwner::OwnerContentChanged() {
  (void)AttachWindowRenderer();
}

}  // namespace layout
}  // namespace mozilla
