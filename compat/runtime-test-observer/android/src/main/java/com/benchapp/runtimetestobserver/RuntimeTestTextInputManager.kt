// Adapted from software-mansion/react-native-reanimated (MIT License,
// Copyright (c) 2016 Software Mansion), tag 4.8.0, apps/fabric-example/android/app/src/main/java/com/fabricexample/RuntimeTestTextInputManager.kt.
// Test glue only (not Worklets implementation).
package com.benchapp.runtimetestobserver

import com.facebook.react.uimanager.annotations.ReactProp
import com.facebook.react.views.textinput.ReactEditText
import com.facebook.react.views.textinput.ReactTextInputManager
import java.util.WeakHashMap

class RuntimeTestTextInputManager : ReactTextInputManager() {
  @ReactProp(name = "accessibilityLabel")
  override fun setAccessibilityLabel(view: ReactEditText, label: String?) {
    labelSetterCalls[view] = (labelSetterCalls[view] ?: 0) + 1
    super.setAccessibilityLabel(view, label)
  }

  companion object {
    private val labelSetterCalls = WeakHashMap<ReactEditText, Int>()

    fun labelSetterCalls(view: ReactEditText): Int? = labelSetterCalls[view]
  }
}
