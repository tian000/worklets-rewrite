#import "RNWorkletsModule.h"

#import <QuartzCore/QuartzCore.h>
#import <React/RCTLog.h>
#import <ReactCommon/CallInvoker.h>
#import <hermes/hermes.h>
#import <jsi/jsi.h>

#include <worklets/Core/FrameCoreEngine.h>

#include <memory>
#include <string>

@interface RNWorkletsDisplayLinkDriver : NSObject
- (void)requestFrame:(std::function<void(double)>)cb;
- (void)invalidate;
@end

@implementation RNWorkletsDisplayLinkDriver {
  CADisplayLink *_displayLink;
  std::function<void(double)> _callback;
}

- (void)requestFrame:(std::function<void(double)>)cb {
  auto sharedCb = std::make_shared<std::function<void(double)>>(std::move(cb));
  dispatch_async(dispatch_get_main_queue(), ^{
    self->_callback = std::move(*sharedCb);
    if (!self->_displayLink) {
      self->_displayLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(onFrame:)];
      [self->_displayLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    }
    self->_displayLink.paused = NO;
  });
}

- (void)onFrame:(CADisplayLink *)link {
  link.paused = YES;
  auto cb = std::move(_callback);
  _callback = nullptr;
  if (cb) {
    cb(link.timestamp * 1000.0);
  }
}

- (void)invalidate {
  dispatch_async(dispatch_get_main_queue(), ^{
    [self->_displayLink invalidate];
    self->_displayLink = nil;
    self->_callback = nullptr;
  });
}

@end

@implementation RNWorkletsModule {
  std::shared_ptr<worklets::FrameCoreEngine> _engine;
  RNWorkletsDisplayLinkDriver *_frameDriver;
}

RCT_EXPORT_MODULE(WorkletsModule)

+ (BOOL)requiresMainQueueSetup {
  return YES;
}

- (void)installJSIBindingsWithRuntime:(facebook::jsi::Runtime &)rnRuntime
                          callInvoker:(const std::shared_ptr<facebook::react::CallInvoker> &)jsCallInvoker {
  if (_engine) {
    return;
  }

  if (!_frameDriver) {
    _frameDriver = [[RNWorkletsDisplayLinkDriver alloc] init];
  }
  __weak RNWorkletsDisplayLinkDriver *weakDriver = _frameDriver;

  worklets::PlatformHooks hooks;

  // P4: always compile eagerly so Hermes doesn't retain lazy compiler state per worklet.
  hooks.createHermesRuntime = [](const std::string & /*name*/) -> std::unique_ptr<facebook::jsi::Runtime> {
    auto config = ::hermes::vm::RuntimeConfig::Builder()
                      .withMicrotaskQueue(true)
                      .withEnableHermesInternal(true)
                      .withCompilationMode(::hermes::vm::ForceEagerCompilation)
                      .build();
    return facebook::hermes::makeHermesRuntime(config);
  };

  hooks.scheduleOnUIThread = [](std::function<void()> job) {
    auto sharedJob = std::make_shared<std::function<void()>>(std::move(job));
    dispatch_async(dispatch_get_main_queue(), ^{
      (*sharedJob)();
    });
  };

  hooks.isOnUIThread = []() -> bool {
    return [NSThread isMainThread];
  };

  auto *rnPtr = &rnRuntime;
  hooks.scheduleOnRNThread = [jsCallInvoker, rnPtr](std::function<void(facebook::jsi::Runtime &)> job) {
    if (!jsCallInvoker || !rnPtr) return;
    jsCallInvoker->invokeAsync([job = std::move(job), rnPtr]() mutable {
      job(*rnPtr);
    });
  };

  hooks.schedulePlatformFrame = [weakDriver](std::function<void(double)> cb) {
    RNWorkletsDisplayLinkDriver *driver = weakDriver;
    if (driver) {
      [driver requestFrame:std::move(cb)];
    }
  };

  hooks.consoleLog = [](const std::string &level, const std::string &msg) {
    NSString *nsMsg = [NSString stringWithUTF8String:msg.c_str()];
    if (level == "error") {
      RCTLogError(@"[worklets] %@", nsMsg);
    } else if (level == "warn") {
      RCTLogWarn(@"[worklets] %@", nsMsg);
    } else {
      RCTLogInfo(@"[worklets] %@", nsMsg);
    }
  };

  hooks.performanceNowMs = []() -> double {
    return CACurrentMediaTime() * 1000.0;
  };

  hooks.timerTimestampMs = []() -> double {
    return [[NSDate date] timeIntervalSince1970] * 1000.0;
  };

  hooks.staticFeatureFlags["RUNTIME_TEST_FLAG"] = true;
  hooks.staticFeatureFlags["IOS_DYNAMIC_FRAMERATE_ENABLED"] = true;
  hooks.staticFeatureFlags["ENABLE_CROSS_RUNTIME_STACK_TRACES"] = true;

  _engine = std::make_shared<worklets::FrameCoreEngine>(rnRuntime, std::move(hooks));
  worklets::FrameCoreEngine::setCurrent(_engine);
  _engine->install();
}

- (NSNumber *)installTurboModule {
  return @(_engine != nullptr);
}

- (NSNumber *)toggleSlowAnimationsOnUIRuntime {
  if (_engine && _engine->uiRunLoop()) {
    return @(_engine->uiRunLoop()->toggleSlowAnimations(true));
  }
  return @NO;
}

- (std::shared_ptr<facebook::react::TurboModule>)getTurboModule:
    (const facebook::react::ObjCTurboModule::InitParams &)params {
  return std::make_shared<facebook::react::NativeWorkletsModuleSpecJSI>(params);
}

- (void)invalidate {
  if (_frameDriver) {
    [_frameDriver invalidate];
    _frameDriver = nil;
  }
  if (_engine) {
    _engine->shutdown();
    if (worklets::FrameCoreEngine::current() == _engine) {
      worklets::FrameCoreEngine::setCurrent(nullptr);
    }
    _engine.reset();
  }
}

@end
