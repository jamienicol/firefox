/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

package org.mozilla.gecko.process;

import android.os.Build;
import org.mozilla.gecko.GeckoThread;
import org.mozilla.gecko.annotation.WrapForJNI;

@WrapForJNI
public enum GeckoProcessType {
  // These need to match the stringified names from the GeckoProcessType enum
  PARENT("default"),
  OBSOLETE1("plugin"),
  CONTENT("tab"),
  IPDLUNITTEST("ipdlunittest"),
  GMPLUGIN("gmplugin"),
  GPU("gpu"),
  VR("vr"),
  RDD("rdd"),
  OBSOLETE3("socket"),
  OBSOLETE2("sandboxbroker"),
  FORKSERVER("forkserver"),
  UTILITY("utility"),
  CONTENT_ISOLATED("isolatedTab"),
  CONTENT_ISOLATED_WITH_ZYGOTE("zygoteTab");

  private final String mGeckoName;

  GeckoProcessType(final String geckoName) {
    mGeckoName = geckoName;
  }

  @Override
  public String toString() {
    return mGeckoName;
  }

  @WrapForJNI
  private static GeckoProcessType fromInt(final int type) {
    return values()[type];
  }

  /**
   * Convenience method to determine what the process type should be based on runtime settings.
   *
   * <p>Note: App Zygote isolated process enabled will take precedence over plain isolated process
   * enabled. Must be SDK 29 or up.
   *
   * <p>Must only be called in the parent process, as the runtime settings are not known in child
   * processes.
   *
   * @return The corresponding process type.
   */
  /* package */ static GeckoProcessType determineContentProcessType() {
    if (GeckoThread.isChildProcess()) {
      throw new IllegalStateException("Content process type is only known in the parent process");
    }
    final GeckoProcessManager pm = GeckoProcessManager.getInstance();
    if (pm.isAppZygoteEnabled() && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
      return GeckoProcessType.CONTENT_ISOLATED_WITH_ZYGOTE;
    } else if (pm.isIsolatedProcessEnabled()) {
      return GeckoProcessType.CONTENT_ISOLATED;
    } else {
      return GeckoProcessType.CONTENT;
    }
  }

  /**
   * Returns a name for the configured content process type, as returned from {@link
   * #determineContentProcessType()}, for use in instrumentation.
   *
   * @return The content process type name.
   */
  @WrapForJNI
  private static String contentProcessTypeName() {
    switch (determineContentProcessType()) {
      case CONTENT_ISOLATED_WITH_ZYGOTE:
        return "zygote";
      case CONTENT_ISOLATED:
        return "isolated";
      default:
        return "privileged";
    }
  }
}
