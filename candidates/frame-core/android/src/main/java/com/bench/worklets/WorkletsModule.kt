package com.bench.worklets

import android.os.Handler
import android.os.Looper
import android.view.Choreographer
import com.facebook.react.bridge.LifecycleEventListener
import com.facebook.react.bridge.ReactApplicationContext
import com.facebook.react.bridge.UiThreadUtil
import com.facebook.react.common.annotations.FrameworkAPI
import com.facebook.react.jstasks.HeadlessJsTaskContext
import com.facebook.react.jstasks.HeadlessJsTaskEventListener
import com.facebook.react.turbomodule.core.CallInvokerHolderImpl

@OptIn(FrameworkAPI::class)
class WorkletsModule(private val reactContext: ReactApplicationContext) :
  NativeWorkletsModuleSpec(reactContext),
  LifecycleEventListener,
  HeadlessJsTaskEventListener {

  companion object {
    const val NAME = "WorkletsModule"
    init {
      System.loadLibrary("worklets")
    }
  }

  private val mainHandler = Handler(Looper.getMainLooper())
  private var hostPaused = false
  private var activeHeadlessTasks = 0

  override fun getName(): String = NAME

  private fun updatePausedState() {
    val shouldPause = hostPaused && activeHeadlessTasks == 0
    nativeSetPaused(shouldPause)
  }

  override fun onHostResume() {
    hostPaused = false
    updatePausedState()
  }

  override fun onHostPause() {
    hostPaused = true
    updatePausedState()
  }

  override fun onHostDestroy() {
    hostPaused = true
    updatePausedState()
  }

  override fun onHeadlessJsTaskStart(taskId: Int) {
    activeHeadlessTasks++
    updatePausedState()
  }

  override fun onHeadlessJsTaskFinish(taskId: Int) {
    if (activeHeadlessTasks > 0) activeHeadlessTasks--
    updatePausedState()
  }

  override fun installTurboModule(): Boolean {
    val jsContext = reactContext.javaScriptContextHolder?.get() ?: 0L
    if (jsContext == 0L) return false
    val callInvokerHolder = reactContext.jsCallInvokerHolder as? CallInvokerHolderImpl ?: return false
    reactContext.addLifecycleEventListener(this)
    HeadlessJsTaskContext.getInstance(reactContext).addTaskEventListener(this)
    return nativeInstall(jsContext, callInvokerHolder)
  }

  override fun toggleSlowAnimationsOnUIRuntime(): Boolean = false

  override fun invalidate() {
    reactContext.removeLifecycleEventListener(this)
    HeadlessJsTaskContext.getInstance(reactContext).removeTaskEventListener(this)
    nativeInvalidate()
    super.invalidate()
  }

  @Suppress("unused")
  fun postOnUIThread(token: Long) {
    mainHandler.post { nativeRunUIJob(token) }
  }

  @Suppress("unused")
  fun isOnUIThread(): Boolean = UiThreadUtil.isOnUiThread()

  @Suppress("unused")
  fun requestPlatformFrame(token: Long) {
    mainHandler.post {
      Choreographer.getInstance().postFrameCallback { frameTimeNanos ->
        nativeRunFrameCallback(token, frameTimeNanos / 1_000_000.0)
      }
    }
  }

  private external fun nativeInstall(jsContext: Long, callInvokerHolder: CallInvokerHolderImpl): Boolean
  private external fun nativeSetPaused(paused: Boolean)
  private external fun nativeInvalidate()
  private external fun nativeRunUIJob(token: Long)
  private external fun nativeRunFrameCallback(token: Long, timestampMs: Double)
}
