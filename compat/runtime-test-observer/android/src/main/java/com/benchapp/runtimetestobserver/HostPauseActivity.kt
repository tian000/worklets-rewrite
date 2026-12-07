// Adapted from software-mansion/react-native-reanimated (MIT License,
// Copyright (c) 2016 Software Mansion), tag 4.8.0, apps/fabric-example/android/app/src/main/java/com/fabricexample/HostPauseActivity.kt.
// Test glue only (not Worklets implementation).
package com.benchapp.runtimetestobserver

import android.app.Activity
import android.os.Bundle

class HostPauseActivity : Activity() {
  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)
    current = this
  }

  override fun onResume() {
    super.onResume()
    onResumed?.invoke()
    onResumed = null
  }

  override fun onDestroy() {
    if (current === this) {
      current = null
    }
    super.onDestroy()
  }

  companion object {
    var current: HostPauseActivity? = null
    var onResumed: (() -> Unit)? = null
  }
}
