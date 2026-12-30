// SPDX-License-Identifier: GPL-3.0-or-later
#import <UIKit/UIKit.h>
#include "display.h"
#include "helper.h"
#include <stdatomic.h>
#include "ikernel.h"
#include "iokit.h"
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <fcntl.h>
#include <unistd.h>

extern const uint8_t guest_blob[], guest_blob_end[];
extern const uint8_t hello_blob[], hello_blob_end[];
extern const uint8_t app_blob[], app_blob_end[];
extern const uint8_t gfx_blob[], gfx_blob_end[];
extern const uint8_t parent_blob[], parent_blob_end[], child_blob[], child_blob_end[];
extern const uint8_t notify_blob[], notify_blob_end[];
extern const uint8_t metal_blob[], metal_blob_end[];
extern const uint8_t prefs_blob[], prefs_blob_end[];
extern const uint8_t screen_blob[], screen_blob_end[];
extern const uint8_t layer_blob[], layer_blob_end[];

// Shared between the UI thread and the guest's thread.
static UIImageView *gScreen;
static UIView *gPanel; // the display of a guest that uses iOS's own way to it
static _Atomic int gShown;
static UILabel *gStatus; // under the picture: how long a run still takes
static BOOL gShell;    // the next run is one with SpringBoard
static BOOL gServices; // the pictures come from a service, among others whose log matters
static _Atomic int gTap, gQuit;
static _Atomic int32_t gTapX, gTapY;

static void presentFrame(const uint32_t *pixels, int width, int height) {
    NSData *copy = [NSData dataWithBytes:pixels length:(NSUInteger)width * height * 4];
    dispatch_async(dispatch_get_main_queue(), ^{
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)copy);
        CGImageRef image = CGImageCreate(width, height, 8, 32, width * 4, space,
            (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big, provider,
            NULL, false, kCGRenderingIntentDefault);
        gScreen.image = [UIImage imageWithCGImage:image];
        CGImageRelease(image);
        CGDataProviderRelease(provider);
        CGColorSpaceRelease(space);
    });
}

static void putPicture(IOSurfaceRef picture) { // on the main thread
    gPanel.hidden = NO;
    if (gPanel.layer.contents == (__bridge id)picture) gPanel.layer.contents = nil; // it has changed inside
    gPanel.layer.contents = (__bridge id)picture;
}

// A guest gave the display a new picture, which the GPU may still be drawing.
static void showSwap(const ik_swap *swap) {
    const int shown = ++gShown;
    if (shown == 1 || shown % 300 == 0) ik_log("  display: %d pictures so far\n", shown);
    ik_glass_swap(swap, putPicture);
}

// The same for a picture that is finished.
static void showSurface(uint32_t surface) {
    int shown = ++gShown;
    if (gServices) { if (shown == 1 || shown % 300 == 0) ik_log("  display: %d pictures so far\n", shown); }
    else if (shown == 5) { ik_log("drawing goes on; not logged from here\n"); ik_mute_log(true); }
    IOSurfaceRef picture = IOSurfaceLookup(surface);
    if (!picture) { ik_log("  display: there is no surface 0x%x\n", surface); return; }
    dispatch_async(dispatch_get_main_queue(), ^{
        putPicture(picture);
        CFRelease(picture);
    });
}

// iOS starts Brew's own shader compiler at the first use of Metal. The guests share it.
static BOOL startShaderCompiler(void) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    MTLRenderPipelineDescriptor *plan = [MTLRenderPipelineDescriptor new];
    id<MTLLibrary> library = [device newLibraryWithSource:@
        "#include <metal_stdlib>\n"
        "vertex float4 corner(uint i [[vertex_id]]) { return float4(float(i % 2), float(i / 2), 0, 1); }\n"
        "fragment float4 fill() { return float4(1); }\n" options:nil error:nil];
    plan.vertexFunction = [library newFunctionWithName:@"corner"];
    plan.fragmentFunction = [library newFunctionWithName:@"fill"];
    plan.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    return library && [device newRenderPipelineStateWithDescriptor:plan error:nil];
}

static int readInput(int32_t point[2]) {
    if (gQuit) return IK_INPUT_QUIT;
    if (!atomic_exchange(&gTap, 0)) return IK_INPUT_NONE;
    point[0] = gTapX;
    point[1] = gTapY;
    return IK_INPUT_TAP;
}

// Full screen view of the guest's framebuffer, with a Stop button.
@interface ScreenController : UIViewController
@end

@implementation ScreenController
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.blackColor;
    gScreen = [[UIImageView alloc] initWithFrame:self.view.bounds];
    gScreen.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    gScreen.contentMode = UIViewContentModeScaleAspectFit;
    gScreen.userInteractionEnabled = YES;
    [gScreen addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapped:)]];
    [self.view addSubview:gScreen];

    gPanel = [[UIView alloc] initWithFrame:self.view.bounds];
    gPanel.autoresizingMask = gScreen.autoresizingMask;
    gPanel.layer.contentsGravity = kCAGravityResizeAspect;
    gPanel.userInteractionEnabled = NO;
    gPanel.hidden = YES;
    [self.view addSubview:gPanel];

    gStatus = [[UILabel alloc] initWithFrame:CGRectMake(16, self.view.bounds.size.height - 70, self.view.bounds.size.width - 32, 40)];
    gStatus.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleTopMargin;
    gStatus.textColor = UIColor.lightGrayColor;
    gStatus.font = [UIFont systemFontOfSize:13];
    gStatus.numberOfLines = 2;
    gStatus.textAlignment = NSTextAlignmentCenter;
    [self.view addSubview:gStatus];

    UIButton *stop = [UIButton buttonWithType:UIButtonTypeSystem];
    [stop setTitle:@"Stop" forState:UIControlStateNormal];
    [stop addTarget:self action:@selector(stop) forControlEvents:UIControlEventTouchUpInside];
    stop.frame = CGRectMake(16, 50, 60, 36);
    [self.view addSubview:stop];
}

- (void)tapped:(UITapGestureRecognizer *)tap {
    // From view points to framebuffer pixels, allowing for the aspect fit bars.
    CGSize view = gScreen.bounds.size;
    CGFloat scale = MIN(view.width / IK_SCREEN_W, view.height / IK_SCREEN_H);
    CGPoint at = [tap locationInView:gScreen];
    CGFloat x = (at.x - (view.width - IK_SCREEN_W * scale) / 2) / scale;
    CGFloat y = (at.y - (view.height - IK_SCREEN_H * scale) / 2) / scale;
    if (x < 0 || y < 0 || x >= IK_SCREEN_W || y >= IK_SCREEN_H) return;
    gTapX = (int32_t)x;
    gTapY = (int32_t)y;
    gTap = 1;
}

- (void)stop {
    gQuit = 1;
    [self dismissViewControllerAnimated:YES completion:nil];
}
@end

// ---- For a computer on the cable. want.txt in Brew's folder names parts of iOS's own files,
// each on a line: the path, where to begin, how much, with tabs between. They are put into
// out/ in numbered pieces, never more than a few at once: the computer takes them away as
// they come, so a full phone is no trouble. The last one is called "done".
#define PIECE (32u << 20)
static BOOL serving; // main thread only
static void serveComputer(NSString *docs, void (^tell)(NSString *text)) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *list = [docs stringByAppendingPathComponent:@"want.txt"], *out = [docs stringByAppendingPathComponent:@"out"];
    if (serving || ![files fileExistsAtPath:list]) return;
    serving = YES;
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *text = [NSString stringWithContentsOfFile:list encoding:NSUTF8StringEncoding error:NULL] ?: @"";
        [files removeItemAtPath:list error:NULL];
        [files removeItemAtPath:out error:NULL];
        [files createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:NULL];
        NSString *half = [docs stringByAppendingPathComponent:@"out.half"]; // one that is still being written
        uint8_t *bytes = malloc(1u << 20);
        unsigned piece = 0;
        unsigned long long given = 0;
        BOOL alone = bytes == NULL;
        for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
            NSArray<NSString *> *parts = [line componentsSeparatedByString:@"\t"];
            if (alone || parts.count != 3 || ![parts[0] hasPrefix:@"/System/"] || [parts[0] containsString:@".."]) continue;
            int from = open(parts[0].fileSystemRepresentation, O_RDONLY);
            unsigned long long at = strtoull(parts[1].UTF8String, NULL, 10), left = strtoull(parts[2].UTF8String, NULL, 10);
            while (from >= 0 && left && !alone) {
                int waits = 0; // the computer is given two minutes for each
                while ([files contentsOfDirectoryAtPath:out error:NULL].count >= 3 && ++waits < 6000) usleep(20000);
                if ((alone = waits >= 6000)) break;
                int to = open(half.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                size_t want = left < PIECE ? (size_t)left : PIECE, have = 0;
                while (to >= 0 && have < want) {
                    ssize_t n = pread(from, bytes, want - have < (1u << 20) ? want - have : (1u << 20), (off_t)(at + have));
                    if (n <= 0 || write(to, bytes, (size_t)n) != n) break;
                    have += (size_t)n;
                }
                if (to >= 0) close(to);
                if (!have) break;
                [files moveItemAtPath:half toPath:[out stringByAppendingPathComponent:[NSString stringWithFormat:@"%05u", piece++]] error:NULL];
                at += have;
                left -= have;
                given += have;
                if (have < want) break; // the file ends here
                NSString *so_far = [NSString stringWithFormat:@"The computer reads iOS's library: %llu MB. Please leave Brew open.", given >> 20];
                dispatch_async(dispatch_get_main_queue(), ^{ tell(so_far); });
            }
            if (from >= 0) close(from);
        }
        free(bytes);
        [files removeItemAtPath:half error:NULL];
        [[NSString stringWithFormat:@"%llu", given] writeToFile:[out stringByAppendingPathComponent:@"done"] atomically:NO
                                                       encoding:NSUTF8StringEncoding error:NULL];
        dispatch_async(dispatch_get_main_queue(), ^{
            serving = NO;
            UIApplication.sharedApplication.idleTimerDisabled = NO;
            tell([NSString stringWithFormat:@"The computer has read %llu MB of iOS's library.", given >> 20]);
        });
    });
}

static BOOL running; // one guest run at a time; main thread only

@interface ViewController : UIViewController
@property (nonatomic, strong) UITextView *output;
@end

@implementation ViewController
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;

    UIButton *run = [UIButton buttonWithType:UIButtonTypeSystem];
    [run setTitle:@"Run guest" forState:UIControlStateNormal];
    [run addTarget:self action:@selector(runGuest) forControlEvents:UIControlEventTouchUpInside];

    self.output = [UITextView new];
    self.output.editable = NO;
    self.output.font = [UIFont monospacedSystemFontOfSize:14 weight:UIFontWeightRegular];
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *trace = [docs stringByAppendingPathComponent:@"trace.txt"];
    ik_set_trace_path(trace.fileSystemRepresentation);
    NSString *last = [self endOf:trace];
    self.output.text = [NSString stringWithFormat:@"Brew build %s, version %@\n%@\n%@\n\nLast run:\n%@", IK_BUILD,
        [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"], ik_jit_ready() ? @"JIT: ready" : @"JIT: off (enable with StikDebug)",
        ik_large_addresses() ? @"Address space: large" : @"Address space: small (one program at a time)", last ?: @"(none)"];

    UIButton *probe = [UIButton buttonWithType:UIButtonTypeSystem];
    [probe setTitle:@"Run probe" forState:UIControlStateNormal];
    [probe addTarget:self action:@selector(runProbe) forControlEvents:UIControlEventTouchUpInside];

    UIButton *dyld = [UIButton buttonWithType:UIButtonTypeSystem];
    [dyld setTitle:@"Run dyld" forState:UIControlStateNormal];
    [dyld addTarget:self action:@selector(runDyld) forControlEvents:UIControlEventTouchUpInside];

    UIButton *app = [UIButton buttonWithType:UIButtonTypeSystem];
    [app setTitle:@"Run app" forState:UIControlStateNormal];
    [app addTarget:self action:@selector(runApp) forControlEvents:UIControlEventTouchUpInside];

    UIButton *gfx = [UIButton buttonWithType:UIButtonTypeSystem];
    [gfx setTitle:@"Run graphics" forState:UIControlStateNormal];
    [gfx addTarget:self action:@selector(runGraphics) forControlEvents:UIControlEventTouchUpInside];

    UIButton *two = [UIButton buttonWithType:UIButtonTypeSystem];
    [two setTitle:@"Run two processes" forState:UIControlStateNormal];
    [two addTarget:self action:@selector(runTwo) forControlEvents:UIControlEventTouchUpInside];

    UIButton *apple = [UIButton buttonWithType:UIButtonTypeSystem];
    [apple setTitle:@"Run notifyd (Apple)" forState:UIControlStateNormal];
    [apple addTarget:self action:@selector(runNotifyd) forControlEvents:UIControlEventTouchUpInside];

    UIButton *notify = [UIButton buttonWithType:UIButtonTypeSystem];
    [notify setTitle:@"Notify through notifyd" forState:UIControlStateNormal];
    [notify addTarget:self action:@selector(runNotify) forControlEvents:UIControlEventTouchUpInside];

    UIButton *first = [UIButton buttonWithType:UIButtonTypeSystem];
    [first setTitle:@"Run launchd (Apple)" forState:UIControlStateNormal];
    [first addTarget:self action:@selector(runLaunchd) forControlEvents:UIControlEventTouchUpInside];

    UIButton *both = [UIButton buttonWithType:UIButtonTypeSystem];
    [both setTitle:@"Notify through launchd" forState:UIControlStateNormal];
    [both addTarget:self action:@selector(runNotifyThroughLaunchd) forControlEvents:UIControlEventTouchUpInside];

    UIButton *metal = [UIButton buttonWithType:UIButtonTypeSystem];
    [metal setTitle:@"Run Metal" forState:UIControlStateNormal];
    [metal addTarget:self action:@selector(runMetal) forControlEvents:UIControlEventTouchUpInside];

    UIButton *screen = [UIButton buttonWithType:UIButtonTypeSystem];
    [screen setTitle:@"Test the screen (IOKit)" forState:UIControlStateNormal];
    [screen addTarget:self action:@selector(runScreen) forControlEvents:UIControlEventTouchUpInside];

    UIButton *settings = [UIButton buttonWithType:UIButtonTypeSystem];
    [settings setTitle:@"Settings through cfprefsd" forState:UIControlStateNormal];
    [settings addTarget:self action:@selector(runSettings) forControlEvents:UIControlEventTouchUpInside];

    UIButton *far = [UIButton buttonWithType:UIButtonTypeSystem];
    [far setTitle:@"notifyd in a helper" forState:UIControlStateNormal];
    [far addTarget:self action:@selector(runNotifyInHelper) forControlEvents:UIControlEventTouchUpInside];

    UIButton *all = [UIButton buttonWithType:UIButtonTypeSystem];
    [all setTitle:@"All services, with a helper" forState:UIControlStateNormal];
    [all addTarget:self action:@selector(runAllWithHelper) forControlEvents:UIControlEventTouchUpInside];

    UIButton *back = [UIButton buttonWithType:UIButtonTypeSystem];
    [back setTitle:@"backboardd on Brew's screen" forState:UIControlStateNormal];
    [back addTarget:self action:@selector(runBackboard) forControlEvents:UIControlEventTouchUpInside];

    UIButton *home = [UIButton buttonWithType:UIButtonTypeSystem];
    [home setTitle:@"SpringBoard (Apple)" forState:UIControlStateNormal];
    [home addTarget:self action:@selector(runSpringBoard) forControlEvents:UIControlEventTouchUpInside];

    UIButton *helpers = [UIButton buttonWithType:UIButtonTypeSystem];
    [helpers setTitle:@"Test helpers" forState:UIControlStateNormal];
    [helpers addTarget:self action:@selector(testHelpers) forControlEvents:UIControlEventTouchUpInside];

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[run, probe, dyld, app, gfx, metal, screen, two, apple, notify, first, both, settings, far, all, back, home, helpers, self.output]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 2;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:16],
        [stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-16],
        [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
    ]];

    // A computer can ask for something at any time while Brew is open and nothing runs.
    [NSTimer scheduledTimerWithTimeInterval:2 repeats:YES block:^(NSTimer *timer) {
        NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
        if (!running) serveComputer(docs, ^(NSString *text) { self.output.text = text; });
    }];
}

// launchd and the test program here, Apple's notifyd in a second process.
- (void)runNotifyInHelper { [self withHelper:^{ [self runNotifyWith:@"launchd" at:"/sbin/launchd"]; }]; }

// Without the test program, which leaves a place in Brew for one more service.
- (void)runAllWithHelper { [self withHelper:^{ [self runLaunchd]; }]; }

// The same with a display of the phone's own size, for Apple's backboardd.
- (void)runBackboard { [self runOnScreen:NO]; }

// And with Apple's SpringBoard in the place of the test program.
- (void)runSpringBoard { [self runOnScreen:YES]; }

- (void)runOnScreen:(BOOL)shell {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    for (NSString *file in shell ? @[@"backboardd", @"SpringBoard"] : @[@"backboardd"]) {
        if ([NSFileManager.defaultManager fileExistsAtPath:[docs stringByAppendingPathComponent:file]]) continue;
        self.output.text = [NSString stringWithFormat:@"%@ is not in Brew's folder yet. Put it there with the other files.", file];
        return;
    }
    [self withHelper:^{
        CGSize pixels = UIScreen.mainScreen.nativeBounds.size;
        ik_panel panel = { (uint32_t)pixels.width, (uint32_t)pixels.height, 458, showSurface, showSwap };
        BOOL compiler = startShaderCompiler();
        gShown = 0;
        gServices = YES;
        gShell = shell;
        ik_set_panel(&panel);
        ScreenController *screen = [ScreenController new];
        screen.modalPresentationStyle = UIModalPresentationFullScreen;
        [self presentViewController:screen animated:YES completion:^{
            if (shell) { [self runService:@"launchd" at:"/sbin/launchd" client:nil]; return; }
            // Something for the window server to show.
            NSString *client = [docs stringByAppendingPathComponent:@"layer.macho"];
            [[NSData dataWithBytes:layer_blob length:(NSUInteger)(layer_blob_end - layer_blob)] writeToFile:client atomically:YES];
            [self runService:@"launchd" at:"/sbin/launchd" client:client];
        }];
        if (!compiler) NSLog(@"no shader compiler");
    }];
}

- (void)withHelper:(void (^)(void))then {
    if (running) return;
    if (!ik_jit_ready()) { self.output.text = @"JIT: off (enable with StikDebug)"; return; }
    running = YES;
    self.output.text = @"starting the helper...";
    brew_start_helper(^(NSString *text, BOOL ready, BOOL failed) {
        self.output.text = [NSString stringWithFormat:@"%@\n%@", self.output.text, text];
        if (!ready && !failed) return;
        running = NO;
        if (ready) then();
    });
}

- (void)testHelpers {
    if (running) return;
    running = YES;
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    brew_test_helpers(docs, ^(NSString *text, BOOL finished) {
        self.output.text = text;
        if (finished) running = NO;
    });
}

- (void)runDyld {
    [self runProgram:hello_blob length:(NSUInteger)(hello_blob_end - hello_blob) name:@"hello.macho"];
}

- (void)runGraphics {
    [self draw:gfx_blob length:(NSUInteger)(gfx_blob_end - gfx_blob) name:@"gfx.macho"];
}

- (void)runMetal {
    [self draw:metal_blob length:(NSUInteger)(metal_blob_end - metal_blob) name:@"metal.macho"];
}

// The guest sees a display of the phone's own size, through IOKit.
- (void)runScreen {
    if (running) return;
    CGSize pixels = UIScreen.mainScreen.nativeBounds.size;
    ik_panel panel = { (uint32_t)pixels.width, (uint32_t)pixels.height, 458, showSurface }; // 458: iPhone 12 Pro Max
    gShown = 0;
    gServices = NO;
    ik_set_panel(&panel);
    [self draw:screen_blob length:(NSUInteger)(screen_blob_end - screen_blob) name:@"screen.macho"];
}

- (void)draw:(const uint8_t *)blob length:(NSUInteger)length name:(NSString *)name {
    if (running) return;
    if (!ik_jit_ready()) {
        self.output.text = @"JIT: off (enable with StikDebug)";
        return;
    }
    gQuit = 0;
    gTap = 0;
    ik_display display = { presentFrame, readInput };
    ik_set_display(&display);
    ScreenController *screen = [ScreenController new];
    screen.modalPresentationStyle = UIModalPresentationFullScreen;
    [self presentViewController:screen animated:YES completion:^{
        [self runProgram:blob length:length name:name];
    }];
}

- (void)runNotifyd { [self runService:@"notifyd" at:"/usr/sbin/notifyd" client:nil]; }
- (void)runLaunchd { [self runService:@"launchd" at:"/sbin/launchd" client:nil]; }

- (void)runNotifyThroughLaunchd { [self runNotifyWith:@"launchd" at:"/sbin/launchd"]; }
- (void)runNotify { [self runNotifyWith:@"notifyd" at:"/usr/sbin/notifyd"]; }

- (void)runSettings {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *client = [docs stringByAppendingPathComponent:@"prefs.macho"];
    [[NSData dataWithBytes:prefs_blob length:(NSUInteger)(prefs_blob_end - prefs_blob)] writeToFile:client atomically:YES];
    [self runService:@"launchd" at:"/sbin/launchd" client:client];
}

- (void)runNotifyWith:(NSString *)service at:(const char *)path {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *client = [docs stringByAppendingPathComponent:@"notify.macho"];
    [[NSData dataWithBytes:notify_blob length:(NSUInteger)(notify_blob_end - notify_blob)]
        writeToFile:client atomically:YES];
    [self runService:service at:path client:client];
}

// `name` is a file in Brew's folder; `path` is where it lives in iOS.
// The log can be 80 MB, and Brew needs its memory for other things.
- (NSString *)endOf:(NSString *)path {
    NSFileHandle *file = [NSFileHandle fileHandleForReadingAtPath:path];
    if (!file) return nil;
    const unsigned long long size = [file seekToEndOfFile], most = 20000;
    [file seekToFileOffset:size > most ? size - most : 0];
    NSString *text = [[NSString alloc] initWithData:[file readDataOfLength:most] encoding:NSISOLatin1StringEncoding];
    [file closeFile];
    return text;
}

- (void)runService:(NSString *)name at:(const char *)path client:(NSString *)client {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *program = [docs stringByAppendingPathComponent:name];
    if (running) return;
    running = YES;
    const BOOL shell = gShell;
    gShell = NO;
    ik_want_shell(shell);
    UIApplication.sharedApplication.idleTimerDisabled = YES; // nobody touches the phone meanwhile
    int seconds = shell ? 240 : client ? (gServices ? 60 : 30) : strcmp(path, "/sbin/launchd") == 0 ? (gServices ? 90 : 40) : 10; // with a client it ends as soon as that does
    NSDate *start = [NSDate date];
    int limit = seconds + (client ? 40 : 0); // a client waits for the service first
    self.output.text = [NSString stringWithFormat:@"running %@...", name];
    [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) {
        if (!running) { [timer invalidate]; gStatus.text = @"The run is over. Tap Stop, then send trace.txt."; return; }
        gStatus.text = [NSString stringWithFormat:@"%.0f s to go. Please leave Brew open.", MAX(0, limit + start.timeIntervalSinceNow)];
        self.output.text = [NSString stringWithFormat:@"running %@: %.0f s (up to about %d s)\nThe log appears here when it ends.",
            name, -start.timeIntervalSinceNow, limit];
    }];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        static char log[1 << 20];
        ik_run_service("/usr/lib/dyld", program.fileSystemRepresentation, path,
                       client.fileSystemRepresentation, seconds, log, sizeof log);
        NSString *text = [NSString stringWithUTF8String:log] ?: @"log is not text, see trace.txt";
        if (text.length > 40000) // the text view crawls with more; trace.txt has it all
            text = [NSString stringWithFormat:@"%@\n...\n%@", [text substringToIndex:2000],
                    [text substringFromIndex:text.length - 30000]];
        dispatch_async(dispatch_get_main_queue(), ^{
            self.output.text = text;
            running = NO;
            UIApplication.sharedApplication.idleTimerDisabled = NO;
            // The services go on, so a screen they draw on stays until Stop is tapped.
            if (self.presentedViewController && !gShown) [self dismissViewControllerAnimated:YES completion:nil];
        });
    });
}

- (void)runTwo {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    [[NSData dataWithBytes:child_blob length:(NSUInteger)(child_blob_end - child_blob)]
        writeToFile:[docs stringByAppendingPathComponent:@"child.macho"] atomically:YES];
    [self runProgram:parent_blob length:(NSUInteger)(parent_blob_end - parent_blob) name:@"parent.macho"];
}

- (void)runApp {
    [self runProgram:app_blob length:(NSUInteger)(app_blob_end - app_blob) name:@"app.macho"];
}

- (void)runProgram:(const uint8_t *)blob length:(NSUInteger)length name:(NSString *)name {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *program = [docs stringByAppendingPathComponent:name];
    [[NSData dataWithBytes:blob length:length] writeToFile:program atomically:YES];

    // The phone's own dyld, unless a copy was put in Brew's Files folder.
    NSString *dyld = [docs stringByAppendingPathComponent:@"dyld"];
    if (![fm fileExistsAtPath:dyld]) dyld = @"/usr/lib/dyld";

    // Off the main thread: a guest waiting on a message must not freeze the app.
    if (running) return;
    running = YES;
    self.output.text = @"running dyld... (trace.txt fills as it goes)";
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        static char log[1 << 20];
        ik_run_dyld(dyld.fileSystemRepresentation, program.fileSystemRepresentation, log, sizeof log);
        ik_set_panel(NULL);
        dispatch_async(dispatch_get_main_queue(), ^{ // nothing left to watch
            if (self.presentedViewController) [self dismissViewControllerAnimated:YES completion:nil];
        });
        NSString *text = [NSString stringWithUTF8String:log] ?: @"log is not text, see trace.txt";
        dispatch_async(dispatch_get_main_queue(), ^{
            self.output.text = text;
            running = NO;
        });
    });
}

- (void)runProbe {
    static char log[8192];
    ik_probe(log, sizeof log);
    self.output.text = [NSString stringWithUTF8String:log];
}

- (void)runGuest {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *sample = [docs stringByAppendingPathComponent:@"sample.macho"];
    NSData *blob = [NSData dataWithBytes:guest_blob length:(NSUInteger)(guest_blob_end - guest_blob)];
    [blob writeToFile:sample atomically:YES];

    // Your own guest.macho in the app's Files folder wins over the sample.
    NSString *path = [docs stringByAppendingPathComponent:@"guest.macho"];
    if (![NSFileManager.defaultManager fileExistsAtPath:path]) path = sample;

    static char log[8192];
    bool ok = ik_run_guest(path.fileSystemRepresentation, log, sizeof log);
    self.output.text = [NSString stringWithFormat:@"%s\n%@", log, ok ? @"PASS" : @"FAIL"];
}
@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [ViewController new];
    [self.window makeKeyAndVisible];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AppDelegate
// A log that just ends says nothing about why, so what iOS does with Brew is in it too.
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    NSDictionary<NSNotificationName, NSString *> *news = @{
        UIApplicationDidReceiveMemoryWarningNotification: @"warns Brew: memory is short",
        UIApplicationWillResignActiveNotification: @"covers Brew's window (a call, the control center or the lock button)",
        UIApplicationDidEnterBackgroundNotification: @"puts Brew in the background, where it is soon paused",
        UIApplicationWillEnterForegroundNotification: @"brings Brew back to the front",
        UIApplicationWillTerminateNotification: @"closes Brew",
    };
    for (NSNotificationName name in news)
        [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) {
            ik_log("#### iOS %s\n", news[name].UTF8String);
        }];
    return YES;
}

// Brew is about to be closed: its iOS hears that the phone is going to be switched off.
- (void)applicationWillTerminate:(UIApplication *)application {
    if (ik_power_news(IK_POWER_OFF)) usleep(1500000); // iOS gives us about five seconds
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
    }
}
