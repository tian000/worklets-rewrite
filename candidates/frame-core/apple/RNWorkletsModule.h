#import <Foundation/Foundation.h>
#import <React/RCTBridgeModule.h>
#import <React/RCTInvalidating.h>
#import <ReactCommon/RCTTurboModuleWithJSIBindings.h>
#import <rnworklets/rnworklets.h>

@interface RNWorkletsModule : NSObject <NativeWorkletsModuleSpec, RCTTurboModuleWithJSIBindings, RCTInvalidating>

@end
