// Starts Brew's helpers. iOS lets an app start its own extensions by name through
// NSExtension, a private part of Foundation; each request gets its own process.
#import <UIKit/UIKit.h>
#include "helper.h"
#include "ikernel.h"

#include <dlfcn.h>

@interface NSExtension : NSObject // private, looked up at run time
+ (instancetype)extensionWithIdentifier:(NSString *)identifier error:(NSError **)error;
- (void)beginExtensionRequestWithInputItems:(NSArray *)items completion:(void (^)(NSUUID *request))completion;
- (int)pidForRequestIdentifier:(NSUUID *)request;
- (void)setRequestCompletionBlock:(void (^)(NSUUID *request, NSArray *items))block;
- (void)setRequestCancellationBlock:(void (^)(NSUUID *request, NSError *error))block;
- (void)setRequestInterruptionBlock:(void (^)(NSUUID *request))block;
@end

@interface HelperTest : NSObject <NSXPCListenerDelegate, BrewLink>
@end

@implementation HelperTest {
    NSString *_folder;
    void (^_update)(NSString *, BOOL);
    NSMutableString *_text;
    NSMutableArray *_extensions;
    NSXPCListener *_listener;
    NSUInteger _shown[3]; // how much of each helper's file has been taken over
    BOOL _over[3];
    int _pids[3], _seconds;
}

- (void)say:(NSString *)text { // main thread only
    [_text appendFormat:@"%@\n", text];
    ik_log("%s\n", text.UTF8String); // also into trace.txt
    _update([_text copy], NO);
}

- (instancetype)initWithFolder:(NSString *)folder update:(void (^)(NSString *, BOOL))update {
    if (!(self = [super init])) return nil;
    _folder = folder;
    _update = update;
    _text = [NSMutableString new];
    _extensions = [NSMutableArray new];
    static char log[1 << 16];
    ik_begin_log(log, sizeof log);
    return self;
}

- (void)start {
    [self say:[NSString stringWithFormat:@"Brew: process %d, JIT %@, room for %d programs", getpid(),
               ik_jit_ready() ? @"ready" : @"off", ik_rooms()]];
    // The signer may have changed the helper's name, so ask the helper itself.
    NSString *place = [NSBundle.mainBundle.builtInPlugInsPath stringByAppendingPathComponent:@"BrewHelper.appex"];
    NSString *name = [NSBundle bundleWithPath:place].bundleIdentifier;
    [self say:[NSString stringWithFormat:@"helper in the app: %@", name ?: @"MISSING (left out when signing?)"]];
    if (!name) { [self finish]; return; }
    _listener = [NSXPCListener anonymousListener];
    _listener.delegate = self;
    [_listener resume];
    for (int number = 1; number <= 2; number++) [self startHelper:number named:name];
    [NSTimer scheduledTimerWithTimeInterval:1 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
}

- (void)startHelper:(int)number named:(NSString *)name {
    [NSFileManager.defaultManager removeItemAtPath:[self fileOf:number] error:nil];
    Class kind = NSClassFromString(@"NSExtension");
    NSError *problem = nil;
    NSExtension *extension = [kind extensionWithIdentifier:name error:&problem];
    if (!extension) {
        [self say:[NSString stringWithFormat:@"helper %d: iOS does not know it: %@", number, problem ?: @"no reason given"]];
        _over[number] = YES;
        return;
    }
    [_extensions addObject:extension];
    void (^over)(NSString *) = ^(NSString *why) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self takeOver:number];
            [self say:[NSString stringWithFormat:@"helper %d: %@", number, why]];
            self->_over[number] = YES;
        });
    };
    [extension setRequestCompletionBlock:^(NSUUID *request, NSArray *items) {
        NSExtensionItem *item = items.firstObject;
        NSString *report = [item isKindOfClass:NSExtensionItem.class] ? item.userInfo[HELPER_REPORT] : nil;
        dispatch_async(dispatch_get_main_queue(), ^{ // its file is enough, if it could write one
            if (report && !self->_shown[number] && ![NSFileManager.defaultManager fileExistsAtPath:[self fileOf:number]])
                [self say:report];
        });
        over(@"answered and ended");
    }];
    [extension setRequestCancellationBlock:^(NSUUID *request, NSError *error) {
        over([NSString stringWithFormat:@"gave up: %@", error]);
    }];
    [extension setRequestInterruptionBlock:^(NSUUID *request) { over(@"was ended by iOS or crashed"); }];

    NSMutableDictionary *info = [@{ HELPER_NUMBER: @(number), HELPER_FOLDER: _folder, HELPER_WAITS: @(number == 1) } mutableCopy];
    char *(*issue)(const char *, const char *, uint32_t) =
        (char *(*)(const char *, const char *, uint32_t))dlsym(RTLD_DEFAULT, "sandbox_extension_issue_file");
    char *pass = issue ? issue("com.apple.app-sandbox.read-write", _folder.fileSystemRepresentation, 0) : NULL;
    if (pass) { info[HELPER_PASS] = @(pass); free(pass); }
    else [self say:@"iOS gives no pass to Brew's folder"];
    // Only the second one gets a line back to Brew: should iOS refuse to send
    // that along, the first still runs.
    if (number == 2) info[HELPER_ENDPOINT] = _listener.endpoint;
    NSExtensionItem *item = [NSExtensionItem new];
    item.userInfo = info;
    @try {
        [extension beginExtensionRequestWithInputItems:@[item] completion:^(NSUUID *request) {
            int pid = request ? [extension pidForRequestIdentifier:request] : 0;
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_pids[number] = pid;
                [self say:[NSString stringWithFormat:@"helper %d: %@", number,
                           request ? [NSString stringWithFormat:@"iOS started process %d", pid] : @"iOS did not start it"]];
                if (!request) self->_over[number] = YES;
                else if (number == 1 && pid > 0) [self askForJIT:pid];
            });
        }];
    } @catch (NSException *problem) {
        [self say:[NSString stringWithFormat:@"helper %d: %@", number, problem.reason]];
        _over[number] = YES;
    }
}

// JIT is given to one process at a time. StikDebug takes the process number in a link.
- (void)askForJIT:(int)pid {
    NSURL *link = [NSURL URLWithString:[NSString stringWithFormat:@"stikjit://enable-jit?bundle-id=%@&pid=%d",
                                        NSBundle.mainBundle.bundleIdentifier, pid]];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        __block UIBackgroundTaskIdentifier task = [UIApplication.sharedApplication beginBackgroundTaskWithExpirationHandler:^{
            [UIApplication.sharedApplication endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        }];
        [UIApplication.sharedApplication openURL:link options:@{} completionHandler:^(BOOL opened) {
            [self say:opened ? @"StikDebug was asked for JIT for helper 1. Come back to Brew when it is done."
                             : @"StikDebug did not open; helper 1 stays without JIT"];
        }];
    });
}

- (NSString *)fileOf:(int)number {
    return [_folder stringByAppendingPathComponent:[NSString stringWithFormat:@"helper-%d.txt", number]];
}

- (void)takeOver:(int)number {
    NSData *all = [NSData dataWithContentsOfFile:[self fileOf:number]];
    if (all.length <= _shown[number]) return;
    NSString *fresh = [[NSString alloc] initWithData:[all subdataWithRange:NSMakeRange(_shown[number], all.length - _shown[number])]
                                            encoding:NSUTF8StringEncoding];
    if (!fresh) return; // in the middle of a letter
    _shown[number] = all.length;
    for (NSString *line in [fresh componentsSeparatedByString:@"\n"]) if (line.length) [self say:line];
}

- (void)tick:(NSTimer *)timer {
    for (int number = 1; number <= 2; number++) [self takeOver:number];
    if (!(_over[1] && _over[2]) && ++_seconds < 150) return;
    [timer invalidate];
    if (_seconds >= 150) [self say:@"no more waiting"];
    [self finish];
}

- (void)finish {
    if (_pids[1] > 0 && _pids[2] > 0)
        [self say:_pids[1] == _pids[2] ? @"both requests went to ONE process" : @"two helpers, two processes"];
    [self say:@"helper test over"];
    [_listener invalidate];
    _update([_text copy], YES);
}

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)line {
    line.exportedInterface = [NSXPCInterface interfaceWithProtocol:@protocol(BrewLink)];
    line.exportedObject = self;
    [line resume];
    return YES;
}

- (void)hello:(int)pid reply:(void (^)(NSString *))reply {
    reply([NSString stringWithFormat:@"Brew (%d) hears helper process %d", getpid(), pid]);
}
@end

void brew_test_helpers(NSString *folder, void (^update)(NSString *text, BOOL finished)) {
    static HelperTest *test; // kept: iOS ends a helper when nobody holds its extension
    test = [[HelperTest alloc] initWithFolder:folder update:update];
    [test start];
}
