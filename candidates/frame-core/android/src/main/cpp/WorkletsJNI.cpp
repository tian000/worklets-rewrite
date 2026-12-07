#include <android/log.h>
#include <fbjni/fbjni.h>
#include <hermes/hermes.h>
#include <jni.h>
#include <jsi/jsi.h>
#include <ReactCommon/CallInvoker.h>
#include <ReactCommon/CallInvokerHolder.h>
#include <worklets/Core/FrameCoreEngine.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace {

JavaVM *gJvm = nullptr;
jobject gModuleGlobalRef = nullptr;
jmethodID gPostOnUIMethod = nullptr;
jmethodID gIsOnUIMethod = nullptr;
jmethodID gRequestFrameMethod = nullptr;

std::mutex gCallbackMu;
int64_t gNextToken = 1;
bool gUIWakeScheduled = false;
std::vector<std::function<void()>> gUIJobQueue;
std::unordered_map<int64_t, std::function<void(double)>> gFrameCallbacks;

JNIEnv *getJNIEnv(bool &attached) {
  attached = false;
  if (!gJvm) return nullptr;
  JNIEnv *env = nullptr;
  jint res = gJvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (res == JNI_EDETACHED) {
    if (gJvm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
      attached = true;
    }
  }
  return env;
}

} // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *) {
  gJvm = vm;
  return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_bench_worklets_WorkletsModule_nativeInstall(
    JNIEnv *env,
    jobject thiz,
    jlong jsContext,
    jobject callInvokerHolderObj) {
  if (jsContext == 0) return JNI_FALSE;

  if (gModuleGlobalRef) {
    env->DeleteGlobalRef(gModuleGlobalRef);
  }
  gModuleGlobalRef = env->NewGlobalRef(thiz);
  jclass cls = env->GetObjectClass(thiz);
  gPostOnUIMethod = env->GetMethodID(cls, "postOnUIThread", "(J)V");
  gIsOnUIMethod = env->GetMethodID(cls, "isOnUIThread", "()Z");
  gRequestFrameMethod = env->GetMethodID(cls, "requestPlatformFrame", "(J)V");
  env->DeleteLocalRef(cls);

  auto *rnRuntime = reinterpret_cast<facebook::jsi::Runtime *>(jsContext);
  auto holderRef = facebook::jni::wrap_alias(
      reinterpret_cast<facebook::react::CallInvokerHolder::javaobject>(callInvokerHolderObj));
  std::shared_ptr<facebook::react::CallInvoker> jsCallInvoker = holderRef->cthis()->getCallInvoker();

  worklets::PlatformHooks hooks;

  // P4: ForceEagerCompilation on Android Hermes.
  hooks.createHermesRuntime = [](const std::string &) -> std::unique_ptr<facebook::jsi::Runtime> {
    auto config = ::hermes::vm::RuntimeConfig::Builder()
                      .withMicrotaskQueue(true)
                      .withEnableHermesInternal(true)
                      .withCompilationMode(::hermes::vm::ForceEagerCompilation)
                      .build();
    return facebook::hermes::makeHermesRuntime(config);
  };

  hooks.scheduleOnUIThread = [](std::function<void()> job) {
    bool shouldPost = false;
    {
      std::lock_guard<std::mutex> lock(gCallbackMu);
      gUIJobQueue.push_back(std::move(job));
      if (!gUIWakeScheduled) {
        gUIWakeScheduled = true;
        shouldPost = true;
      }
    }
    if (!shouldPost) return;
    bool attached = false;
    JNIEnv *e = getJNIEnv(attached);
    if (e && gModuleGlobalRef && gPostOnUIMethod) {
      e->CallVoidMethod(gModuleGlobalRef, gPostOnUIMethod, static_cast<jlong>(0));
    }
    if (attached) gJvm->DetachCurrentThread();
  };

  hooks.isOnUIThread = []() -> bool {
    bool attached = false;
    JNIEnv *e = getJNIEnv(attached);
    bool res = false;
    if (e && gModuleGlobalRef && gIsOnUIMethod) {
      res = e->CallBooleanMethod(gModuleGlobalRef, gIsOnUIMethod) == JNI_TRUE;
    }
    if (attached) gJvm->DetachCurrentThread();
    return res;
  };

  hooks.scheduleOnRNThread = [jsCallInvoker, rnRuntime](std::function<void(facebook::jsi::Runtime &)> job) {
    if (!jsCallInvoker || !rnRuntime) return;
    jsCallInvoker->invokeAsync([job = std::move(job), rnRuntime]() mutable {
      job(*rnRuntime);
    });
  };

  hooks.schedulePlatformFrame = [](std::function<void(double)> cb) {
    int64_t token = 0;
    {
      std::lock_guard<std::mutex> lock(gCallbackMu);
      token = gNextToken++;
      gFrameCallbacks.emplace(token, std::move(cb));
    }
    bool attached = false;
    JNIEnv *e = getJNIEnv(attached);
    if (e && gModuleGlobalRef && gRequestFrameMethod) {
      e->CallVoidMethod(gModuleGlobalRef, gRequestFrameMethod, static_cast<jlong>(token));
    }
    if (attached) gJvm->DetachCurrentThread();
  };

  hooks.consoleLog = [](const std::string &level, const std::string &msg) {
    int prio = level == "error" ? ANDROID_LOG_ERROR : (level == "warn" ? ANDROID_LOG_WARN : ANDROID_LOG_INFO);
    __android_log_print(prio, "WorkletsFrameCore", "%s", msg.c_str());
  };

  hooks.staticFeatureFlags["RUNTIME_TEST_FLAG"] = true;
  hooks.staticFeatureFlags["IOS_DYNAMIC_FRAMERATE_ENABLED"] = true;
  hooks.staticFeatureFlags["ENABLE_CROSS_RUNTIME_STACK_TRACES"] = true;

  auto engine = std::make_shared<worklets::FrameCoreEngine>(*rnRuntime, std::move(hooks));
  worklets::FrameCoreEngine::setCurrent(engine);
  engine->install();

  return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_bench_worklets_WorkletsModule_nativeSetPaused(JNIEnv *, jobject, jboolean paused) {
  if (auto eng = worklets::FrameCoreEngine::current()) {
    if (auto loop = eng->uiRunLoop()) {
      loop->setPaused(paused == JNI_TRUE);
    }
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_bench_worklets_WorkletsModule_nativeInvalidate(JNIEnv *env, jobject) {
  if (auto eng = worklets::FrameCoreEngine::current()) {
    eng->shutdown();
    worklets::FrameCoreEngine::setCurrent(nullptr);
  }
  {
    std::lock_guard<std::mutex> lock(gCallbackMu);
    gUIJobQueue.clear();
    gUIWakeScheduled = false;
    gFrameCallbacks.clear();
  }
  if (gModuleGlobalRef) {
    env->DeleteGlobalRef(gModuleGlobalRef);
    gModuleGlobalRef = nullptr;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_bench_worklets_WorkletsModule_nativeRunUIJob(JNIEnv *, jobject, jlong) {
  while (true) {
    std::vector<std::function<void()>> batch;
    {
      std::lock_guard<std::mutex> lock(gCallbackMu);
      if (gUIJobQueue.empty()) {
        gUIWakeScheduled = false;
        return;
      }
      batch.swap(gUIJobQueue);
    }
    for (auto &job : batch) {
      if (job) job();
    }
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_bench_worklets_WorkletsModule_nativeRunFrameCallback(JNIEnv *, jobject, jlong token, jdouble timestampMs) {
  std::function<void(double)> cb;
  {
    std::lock_guard<std::mutex> lock(gCallbackMu);
    auto it = gFrameCallbacks.find(token);
    if (it != gFrameCallbacks.end()) {
      cb = std::move(it->second);
      gFrameCallbacks.erase(it);
    }
  }
  if (cb) cb(timestampMs);
}
