#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include "../../core/app_controller.h"
#include "../audio_backend.h"
#include "room_calibrator.h"
#include "driver/output.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

static std::string ensureAppSupportFilePath(NSString* filename) {
    NSFileManager* fm = [NSFileManager defaultManager];
    NSURL* appSupport = [[fm URLsForDirectory:NSApplicationSupportDirectory
                                    inDomains:NSUserDomainMask] firstObject];
    NSURL* dir = [appSupport URLByAppendingPathComponent:@"AudioSplit" isDirectory:YES];
    [fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSURL* fileUrl = [dir URLByAppendingPathComponent:filename];
    return std::string([[fileUrl path] UTF8String]);
}

static std::string ensureStateFilePath() {
    return ensureAppSupportFilePath(@"state.json");
}

@interface AudioSplitAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate, WKScriptMessageHandler, NSMenuDelegate>
@property (strong) NSWindow* window;
@property (strong) WKWebView* webView;
@property (strong) NSStatusItem* statusItem;
@property (strong) NSTimer* telemetryTimer;
@end

@implementation AudioSplitAppDelegate {
    std::unique_ptr<audiosplit::AppController> _controller;
    dispatch_queue_t _controlQueue;
    dispatch_source_t _serviceTimer;
    BOOL _menuIsOpen;
    BOOL _lastRouting;
    BOOL _lastRunning;
    __weak NSSlider* _masterSlider;
}

- (void)setupMainMenu {
    NSMenu* menubar = [[NSMenu alloc] init];
    NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
    [menubar addItem:appMenuItem];
    [NSApp setMainMenu:menubar];

    NSMenu* appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"显示控制面板" action:@selector(showMainWindow:) keyEquivalent:@"0"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"退出 AudioSplit" action:@selector(quitApp:) keyEquivalent:@"q"];
    [appMenuItem setSubmenu:appMenu];

    // Standard Edit menu so Cmd+C / Cmd+V / Cmd+A work inside WKWebView inputs/modals
    NSMenuItem* editMenuItem = [[NSMenuItem alloc] init];
    [menubar addItem:editMenuItem];
    NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"编辑"];
    [editMenu addItemWithTitle:@"剪切" action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:@"拷贝" action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:@"粘贴" action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:@"全选" action:@selector(selectAll:) keyEquivalent:@"a"];
    [editMenuItem setSubmenu:editMenu];
}

- (void)setupStatusBar {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    [self rebuildStatusMenu];
}

- (void)rebuildStatusMenu {
    if (!self.statusItem || !_controller || _menuIsOpen) return;
    const bool running = _controller->isEngineRunning();
    _lastRunning = running;
    _lastRouting = _controller->isRouting();
    self.statusItem.button.title = !running ? @"🔈 分频" : _lastRouting ? @"🔊 分频中" : @"🔈 直通";

    NSMenu* menu = [[NSMenu alloc] init];
    menu.delegate = self;
    NSMenuItem* openItem = [[NSMenuItem alloc] initWithTitle:@"打开 AudioSplit 控制面板"
                                                      action:@selector(showMainWindow:)
                                               keyEquivalent:@""];
    [menu addItem:openItem];

    NSMenuItem* toggleItem = [[NSMenuItem alloc] initWithTitle:(running ? @"停止分频引擎" : @"启动分频引擎")
                                                        action:@selector(toggleEngineFromMenu:)
                                                 keyEquivalent:@""];
    [menu addItem:toggleItem];
    [menu addItem:[NSMenuItem separatorItem]];

    // Native overall 2.1 Master Volume slider (0-100% perceptual nonlinear loudness taper)
    {
        double curDb = _controller->masterGainDb();
        double curPct = std::round(audiosplit::dbToVolume(curDb) * 100.0);
        NSView* volView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 220, 44)];
        NSTextField* lbl = [NSTextField labelWithString:(curPct <= 0.5
            ? @"整体音量：静音"
            : [NSString stringWithFormat:@"整体音量：%.0f%% (%.1f dB)", curPct, curDb])];
        lbl.frame = NSMakeRect(14, 24, 192, 16);
        lbl.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium];
        lbl.tag = 9001;
        [volView addSubview:lbl];

        NSSlider* slider = [NSSlider sliderWithValue:curPct minValue:0.0 maxValue:100.0 target:self action:@selector(masterVolumeSliderChanged:)];
        slider.frame = NSMakeRect(14, 4, 192, 18);
        slider.continuous = YES;
        _masterSlider = slider;
        [volView addSubview:slider];

        NSMenuItem* volItem = [[NSMenuItem alloc] init];
        volItem.view = volView;
        [menu addItem:volItem];
        [menu addItem:[NSMenuItem separatorItem]];
    }

    auto presets = _controller->listPresetSummaries();
    std::string activeId = _controller->activePresetId();
    for (const auto& kv : presets) {
        NSString* title = [NSString stringWithUTF8String:kv.second.c_str()];
        NSMenuItem* pItem = [[NSMenuItem alloc] initWithTitle:title
                                                       action:@selector(selectPresetFromMenu:)
                                                keyEquivalent:@""];
        pItem.representedObject = [NSString stringWithUTF8String:kv.first.c_str()];
        pItem.state = (kv.first == activeId) ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:pItem];
    }

    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"退出 AudioSplit" action:@selector(quitApp:) keyEquivalent:@"q"];
    self.statusItem.menu = menu;
}

- (void)evalJS:(NSString*)js {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.webView) {
            [self.webView evaluateJavaScript:js completionHandler:nil];
        }
    });
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    [self setupMainMenu];
    _controlQueue = dispatch_queue_create("com.audiosplit.control", DISPATCH_QUEUE_SERIAL);

    auto backend = audiosplit::createPlatformAudioBackend();
    _controller = std::make_unique<audiosplit::AppController>(std::move(backend), ensureStateFilePath());

    __weak AudioSplitAppDelegate* weakSelf = self;
    _controller->setSnapshotEmitter([weakSelf](const std::string& json) {
        NSString* nsJson = [NSString stringWithUTF8String:json.c_str()];
        if (!nsJson) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            AudioSplitAppDelegate* strongSelf = weakSelf;
            if (!strongSelf) return;
            NSString* js = [NSString stringWithFormat:@"window.__onAudioSplitSnapshot && window.__onAudioSplitSnapshot(%@);", nsJson];
            [strongSelf.webView evaluateJavaScript:js completionHandler:nil];
            [strongSelf rebuildStatusMenu];
        });
    });

    _controller->setTelemetryEmitter([weakSelf](const std::string& json) {
        NSString* nsJson = [NSString stringWithUTF8String:json.c_str()];
        if (!nsJson) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            AudioSplitAppDelegate* strongSelf = weakSelf;
            if (!strongSelf) return;
            NSString* js = [NSString stringWithFormat:@"window.__onAudioSplitTelemetry && window.__onAudioSplitTelemetry(%@);", nsJson];
            [strongSelf.webView evaluateJavaScript:js completionHandler:nil];
        });
    });

    _serviceTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _controlQueue);
    dispatch_source_set_timer(_serviceTimer, DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(_serviceTimer, ^{
        AudioSplitAppDelegate* owner = weakSelf;
        if (owner && owner->_controller) owner->_controller->serviceDevices();
    });
    dispatch_resume(_serviceTimer);

    // Window & WKWebView
    NSRect frame = NSMakeRect(0, 0, 1180, 890);
    NSWindowStyleMask style = NSWindowStyleMaskTitled |
                              NSWindowStyleMaskClosable |
                              NSWindowStyleMaskMiniaturizable |
                              NSWindowStyleMaskResizable;
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:style
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"AudioSplit · 跨平台多音箱自由分频器";
    self.window.minSize = NSMakeSize(820, 620);
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
    self.window.backgroundColor = [NSColor colorWithRed:0.957 green:0.965 blue:0.976 alpha:1.0];
    self.window.delegate = self;
    [self.window center];

    WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
    [config.userContentController addScriptMessageHandler:self name:@"audiosplit"];

    self.webView = [[WKWebView alloc] initWithFrame:self.window.contentView.bounds configuration:config];
    self.webView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [self.webView setValue:@NO forKey:@"drawsBackground"];
    [self.window.contentView addSubview:self.webView];

    // Load bundled ui/index.html (or fallback to ./ui/index.html when run from repo root)
    NSURL* uiDir = [[[NSBundle mainBundle] resourceURL] URLByAppendingPathComponent:@"ui" isDirectory:YES];
    NSURL* indexUrl = [uiDir URLByAppendingPathComponent:@"index.html"];
    if (![[NSFileManager defaultManager] fileExistsAtPath:indexUrl.path]) {
        NSString* cwd = [[NSFileManager defaultManager] currentDirectoryPath];
        uiDir = [NSURL fileURLWithPath:[cwd stringByAppendingPathComponent:@"ui"] isDirectory:YES];
        indexUrl = [uiDir URLByAppendingPathComponent:@"index.html"];
    }
    [self.webView loadFileURL:indexUrl allowingReadAccessToURL:uiDir];

    [self setupStatusBar];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    // 20 Hz telemetry timer for smooth meters
    self.telemetryTimer = [NSTimer scheduledTimerWithTimeInterval:0.05
                                                           repeats:YES
                                                             block:^(NSTimer* _Nonnull timer) {
        if (weakSelf && self->_controller) {
            if (self->_controller->syncOutput()) {
                const double db = self->_controller->masterGainDb();
                const double pct = std::round(audiosplit::dbToVolume(db) * 100);
                self->_masterSlider.doubleValue = pct;
                NSTextField* label = [self->_masterSlider.superview viewWithTag:9001];
                label.stringValue = pct <= 0 ? @"整体音量：静音" :
                    [NSString stringWithFormat:@"整体音量：%.0f%% (%.1f dB)", pct, db];
                NSString* js = [NSString stringWithFormat:
                    @"window.__onAudioSplitVolume && window.__onAudioSplitVolume(%.6f);", db];
                [self.webView evaluateJavaScript:js completionHandler:nil];
            }
            if (self->_lastRouting != self->_controller->isRouting() ||
                self->_lastRunning != self->_controller->isEngineRunning()) [self rebuildStatusMenu];
            self->_controller->pollTelemetry();
        }
    }];
    [[NSRunLoop mainRunLoop] addTimer:self.telemetryTimer forMode:NSRunLoopCommonModes];
}

- (void)userContentController:(WKUserContentController*)userContentController
      didReceiveScriptMessage:(WKScriptMessage*)message {
    if (![message.body isKindOfClass:[NSDictionary class]] || !_controller) return;
    NSDictionary* dict = (NSDictionary*)message.body;
    NSString* action = dict[@"action"];
    id payloadObj = dict[@"payload"];
    if (![action isKindOfClass:[NSString class]]) return;

    std::string payloadJson = "{}";
    if (payloadObj && [NSJSONSerialization isValidJSONObject:payloadObj]) {
        NSData* data = [NSJSONSerialization dataWithJSONObject:payloadObj options:0 error:nil];
        if (data) {
            payloadJson.assign(static_cast<const char*>(data.bytes), data.length);
        }
    }

    std::string actionStr([action UTF8String]);
    if (actionStr == "saveCalibrationBatch" || actionStr == "applyCalibration" || actionStr == "saveCalibration" || actionStr == "overwriteCalibration" ||
        actionStr == "saveCalibrationOnly" || actionStr == "overwriteCalibrationOnly") {
        auto error = _controller->confirmCalibration(actionStr, payloadJson);
        auto escaped = audiosplit::PresetStore::escapeJsonString(error);
        [self evalJS:[NSString stringWithFormat:@"window.__onAudioSplitTuningResult(\"%s\");", escaped.c_str()]];
        return;
    }
    if (actionStr == "readRoomReport") {
        const auto path = ensureAppSupportFilePath(@"room_measurement.json");
        NSString* file = [NSString stringWithUTF8String:path.c_str()];
        NSDictionary* info = [[NSFileManager defaultManager] attributesOfItemAtPath:file error:nil];
        NSData* data = info.fileSize <= 65536 ? [NSData dataWithContentsOfFile:file] : nil;
        id report = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
        NSData* json = [report isKindOfClass:NSDictionary.class]
            ? [NSJSONSerialization dataWithJSONObject:report options:0 error:nil] : nil;
        NSString* value = json ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"null";
        [self evalJS:[NSString stringWithFormat:@"window.__onAudioSplitReport(%@, %.0f);",
                      value, info.fileModificationDate.timeIntervalSince1970]];
        return;
    }
    if (actionStr == "startRoomMeasure" || actionStr == "startQuickDelay") {
        const bool quickOnly = (actionStr == "startQuickDelay");
        __weak AudioSplitAppDelegate* weakSelf = self;
        dispatch_async(_controlQueue, ^{
            AudioSplitAppDelegate* strongSelf = weakSelf;
            if (!strongSelf || !strongSelf->_controller) return;
            if (!strongSelf->_controller->isEngineRunning()) {
                strongSelf->_controller->handleUIMessage("startEngine", "{}");
            }
            std::array<std::string, 2> devices;
            if (!strongSelf->_controller->canMeasure(&devices)) {
                NSString* errJson = @"{\"running\":false,\"percent\":0,\"message\":\"请确认 A、B 已连接到不同设备，重新启动分频并在系统声音中选择 AudioSplit 双音响\",\"done\":true,\"ok\":false}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    NSString* js = [NSString stringWithFormat:@"window.__onAudioSplitCalibration && window.__onAudioSplitCalibration(%@);", errJson];
                    [strongSelf.webView evaluateJavaScript:js completionHandler:nil];
                });
                return;
            }
            std::string reportPath = ensureAppSupportFilePath(@"room_measurement.json");
            audiosplit::runMacOSRoomMeasurement(strongSelf->_controller->engine(), reportPath, devices, quickOnly, [weakSelf](const std::string& statusJson) {
                NSString* nsJson = [NSString stringWithUTF8String:statusJson.c_str()];
                if (!nsJson) return;
                dispatch_async(dispatch_get_main_queue(), ^{
                    AudioSplitAppDelegate* s = weakSelf;
                    if (!s) return;
                    NSString* js = [NSString stringWithFormat:@"window.__onAudioSplitCalibration && window.__onAudioSplitCalibration(%@);", nsJson];
                    [s.webView evaluateJavaScript:js completionHandler:nil];
                });
            });
        });
        return;
    }

    // Run engine lifecycle & device operations off the main thread so macOS permission dialogs / HAL never block UI
    if (actionStr == "startEngine" || actionStr == "stopEngine" || actionStr == "setDevices" || actionStr == "refreshDevices") {
        dispatch_async(_controlQueue, ^{
            if (self->_controller) {
                self->_controller->handleUIMessage(actionStr, payloadJson);
            }
        });
    } else {
        _controller->handleUIMessage(actionStr, payloadJson);
    }
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    // Keep audio engine running in menu bar when closing the window
    [self.window orderOut:nil];
    return NO;
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    [self showMainWindow:nil];
    return YES;
}

- (void)showMainWindow:(id)sender {
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)toggleEngineFromMenu:(id)sender {
    dispatch_async(_controlQueue, ^{
        if (self->_controller) {
            self->_controller->toggleEngine();
        }
    });
}

- (void)menuWillOpen:(NSMenu*)menu {
    _menuIsOpen = YES;
}

- (void)menuDidClose:(NSMenu*)menu {
    _menuIsOpen = NO;
    [self rebuildStatusMenu];
}

- (void)masterVolumeSliderChanged:(NSSlider*)sender {
    double pct = std::clamp(std::round(sender.doubleValue), 0.0, 100.0);
    double db = audiosplit::volumeToDb(pct / 100.0);
    NSTextField* lbl = [sender.superview viewWithTag:9001];
    if (lbl) {
        lbl.stringValue = (pct <= 0.5)
            ? @"整体音量：静音"
            : [NSString stringWithFormat:@"整体音量：%.0f%% (%.1f dB)", pct, db];
    }
    if (_controller) {
        _controller->setMasterGainDb(db);
    }
}

- (void)selectPresetFromMenu:(NSMenuItem*)sender {
    NSString* pid = sender.representedObject;
    if (_controller && [pid isKindOfClass:[NSString class]]) {
        _controller->applyPresetById([pid UTF8String]);
    }
}

- (void)quitApp:(id)sender {
    if (self.telemetryTimer) {
        [self.telemetryTimer invalidate];
        self.telemetryTimer = nil;
    }
    [NSApp terminate:nil];
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    [self.telemetryTimer invalidate];
    if (_serviceTimer) dispatch_source_cancel(_serviceTimer);
    if (_controlQueue) dispatch_sync(_controlQueue, ^{});
    if (_controller) {
        _controller->stopEngine();
        _controller.reset();
    }
}

@end

int main(int argc, const char* argv[]) {
    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        AudioSplitAppDelegate* delegate = [[AudioSplitAppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
