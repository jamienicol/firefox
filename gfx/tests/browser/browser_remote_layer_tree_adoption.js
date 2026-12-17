/* Any copyright is dedicated to the Public Domain.
 * http://creativecommons.org/publicdomain/zero/1.0/ */

"use strict";

// APZ records each hit on the target layer tree.
function hitCount(frame) {
  return SpecialPowers.spawn(frame, [], () => {
    return content.windowUtils.getCompositorAPZTestData().hitResults.length;
  });
}

async function waitForFrameHit(win, frame) {
  const utils = win.windowUtils;
  const before = await hitCount(frame);
  await TestUtils.waitForCondition(async () => {
    const rect = utils.getBoundsWithoutFlushing(win.gBrowser.selectedBrowser);
    utils.sendMozMouseHitTestEvent(
      rect.x + rect.width / 2,
      rect.y + rect.height / 2
    );
    return (await hitCount(frame)) > before;
  }, "The compositor should hit the remote iframe in this window");
}

add_task(async function testRemoteFrameAdoption() {
  await SpecialPowers.pushPrefEnv({
    set: [
      ["apz.test.logging_enabled", true],
      ["test.events.async.enabled", true],
    ],
  });
  const tab = await BrowserTestUtils.openNewForegroundTab(
    gBrowser,
    "https://example.com/"
  );
  registerCleanupFunction(async () => {
    if (tab.isConnected) {
      await BrowserTestUtils.removeTab(tab);
    }
  });

  const browser = tab.linkedBrowser;
  await SpecialPowers.spawn(browser, [], async () => {
    const frame = content.document.createElement("iframe");
    frame.style.cssText =
      "position: fixed; inset: 0; width: 100%; height: 100%";
    frame.src = "https://example.org/";
    const loaded = ContentTaskUtils.waitForEvent(frame, "load");
    content.document.body.appendChild(frame);
    await loaded;
  });
  const context = browser.browsingContext;
  const child = context.children[0];
  Assert.notEqual(
    child.currentWindowGlobal.osPid,
    context.currentWindowGlobal.osPid,
    "The iframe should have its own content process"
  );
  await SpecialPowers.spawn(child, [], () => {
    content.document.body.style.height = "200vh";
  });
  await waitForFrameHit(window, child);

  const win = await BrowserTestUtils.openNewBrowserWindow();
  try {
    Assert.ok(win.gBrowser.adoptTab(tab, { selectTab: true }), "Moved the tab");
    await waitForFrameHit(win, child);
  } finally {
    await BrowserTestUtils.closeWindow(win);
  }
});
