#import <UIKit/UIKit.h>
#include "ikernel.h"

extern const uint8_t guest_blob[], guest_blob_end[];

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
    NSString *last = [NSString stringWithContentsOfFile:trace encoding:NSUTF8StringEncoding error:nil];
    self.output.text = [NSString stringWithFormat:@"%@\n\nLast run:\n%@",
        ik_jit_ready() ? @"JIT: ready" : @"JIT: off (enable with StikDebug)", last ?: @"(none)"];

    UIButton *probe = [UIButton buttonWithType:UIButtonTypeSystem];
    [probe setTitle:@"Run probe" forState:UIControlStateNormal];
    [probe addTarget:self action:@selector(runProbe) forControlEvents:UIControlEventTouchUpInside];

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[run, probe, self.output]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 12;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:16],
        [stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-16],
        [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
    ]];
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
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
    }
}
