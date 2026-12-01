/* Any copyright is dedicated to the Public Domain.
   http://creativecommons.org/publicdomain/zero/1.0/ */

const { TestUtils } = ChromeUtils.importESModule(
  "resource://testing-common/TestUtils.sys.mjs"
);

createAppInfo("xpcshell@tests.mozilla.org", "XPCShell", "1", "10.0");
do_get_profile();

function getProfileFile(name) {
  let file = Services.dirsvc.get("ProfLD", Ci.nsIFile);
  file.append(name);
  return file;
}

add_task(async function test_resume() {
  let canary = getProfileFile(".startup-incomplete");
  let resumedCanary = getProfileFile(".startup-incomplete-resumed");

  try {
    Services.startup.trackStartupCrashBegin();
  } catch (e) {}

  Services.startup.trackStartupCrashResume();
  Assert.ok(
    !resumedCanary.exists(),
    "Resuming before tracking has ended does nothing"
  );

  canary.create(Ci.nsIFile.NORMAL_FILE_TYPE, 0o666);
  Services.startup.trackStartupCrashEnd();
  Services.startup.trackStartupCrashResume();
  Assert.ok(
    resumedCanary.exists(),
    "Resuming creates the resumed canary synchronously"
  );
  await TestUtils.waitForCondition(
    () => !canary.exists(),
    "Ending tracking removes the canary"
  );
  Assert.ok(
    resumedCanary.exists(),
    "Removing the canary leaves the resumed canary alone"
  );

  canary.create(Ci.nsIFile.NORMAL_FILE_TYPE, 0o666);
  Services.startup.trackStartupCrashEnd();
  await TestUtils.waitForCondition(
    () => !resumedCanary.exists(),
    "Ending resumed tracking removes the resumed canary"
  );
  Assert.ok(canary.exists(), "Ending resumed tracking leaves the canary alone");
  canary.remove(false);

  Services.startup.trackStartupCrashResume();
  Assert.ok(!resumedCanary.exists(), "Tracking can only be resumed once");
});
