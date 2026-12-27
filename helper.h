// What Brew and its helpers say to each other.
#pragma once
#import <Foundation/Foundation.h>

// Keys of the request that starts a helper, and of its answer.
#define HELPER_NUMBER   @"number"
#define HELPER_FOLDER   @"folder"   // a bookmark of Brew's folder, which also opens it to the helper
#define HELPER_WAITS    @"waits"    // whether it should wait for JIT and use it
#define HELPER_COUNT    3
#define HELPER_ENDPOINT @"endpoint" // where Brew takes calls
#define HELPER_REPORT   @"report"

@protocol BrewLink
- (void)hello:(int)pid reply:(void (^)(NSString *words))reply;
@end

// Starts three helpers and collects what they report. `update` gets the text so
// far, on the main thread; `finished` is true the last time.
void brew_test_helpers(NSString *folder, void (^update)(NSString *text, BOOL finished));
