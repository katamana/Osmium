#include "AdaptiveAudioEncoding.h"
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <ApplicationServices/ApplicationServices.h>
#include <AudioToolbox/AudioToolbox.h>
#include <Carbon/Carbon.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h> // [osmium-diag]
#include <mbedtls/platform_util.h>
#include "AndroidAudioEngine.h"
#include "MobileTransport.h"
#include "OsmiumFec.h"
#include "WanVideoPolicy.h"
#include "VideoStreamLimits.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// Private CoreGraphics virtual display interfaces resolved dynamically at runtime via NSClassFromString.
@interface CGVirtualDisplayMode : NSObject
@property(readonly, nonatomic) unsigned int width;
@property(readonly, nonatomic) unsigned int height;
@property(readonly, nonatomic) double refreshRate;
- (instancetype)initWithWidth:(unsigned int)width height:(unsigned int)height refreshRate:(double)refreshRate;
@end

@interface CGVirtualDisplaySettings : NSObject
@property(nonatomic) unsigned int hiDPI;
@property(retain, nonatomic) NSArray<CGVirtualDisplayMode*>* modes;
@end

@interface CGVirtualDisplayDescriptor : NSObject
@property(retain, nonatomic) dispatch_queue_t queue;
@property(retain, nonatomic) NSString* name;
@property(nonatomic) unsigned int maxPixelsWide;
@property(nonatomic) unsigned int maxPixelsHigh;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) unsigned int productID;
@property(nonatomic) unsigned int vendorID;
@property(nonatomic) unsigned int serialNum;
@property(nonatomic) CGPoint redPrimary;
@property(nonatomic) CGPoint greenPrimary;
@property(nonatomic) CGPoint bluePrimary;
@property(nonatomic) CGPoint whitePoint;
@property(copy, nonatomic) void (^terminationHandler)(id, id);
@end

@interface CGVirtualDisplay : NSObject
@property(readonly, nonatomic) CGDirectDisplayID displayID;
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor*)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings*)settings;
@end

using namespace osmium::mobile;
namespace proto = osmium::proto;
namespace video = osmium::video;
namespace {
constexpr int64_t kRemoteInputTag = 0x4f534d49554d;
constexpr uint32_t kMaxVirtualDisplaySlots = 8;
constexpr uint64_t kCaptureRecoveryMs = 9000;

enum class CaptureResult { Ended, Reconfigure, Interrupted, Failed };

bool HasHostInputAccess() {
    return AXIsProcessTrusted() || CGPreflightPostEventAccess();
}

struct DisplayModeInfo {
    int width = 0;
    int height = 0;
    double refreshRate = 0;
};

DisplayModeInfo ReadDisplayMode(CGDirectDisplayID display) {
    DisplayModeInfo info;
    if (auto mode = CGDisplayCopyDisplayMode(display)) {
        info.width = static_cast<int>(CGDisplayModeGetPixelWidth(mode));
        info.height = static_cast<int>(CGDisplayModeGetPixelHeight(mode));
        info.refreshRate = CGDisplayModeGetRefreshRate(mode);
        CGDisplayModeRelease(mode);
    }
    if (info.width <= 0 || info.height <= 0) {
        info.width = static_cast<int>(CGDisplayPixelsWide(display));
        info.height = static_cast<int>(CGDisplayPixelsHigh(display));
    }
    return info;
}

struct VirtualDisplayRegistry {
    std::mutex mutex;
    std::unordered_map<uint32_t, CGVirtualDisplay*> slots;
    std::unordered_set<CGDirectDisplayID> displayIds;
};

VirtualDisplayRegistry& VirtualDisplays() {
    static VirtualDisplayRegistry registry;
    return registry;
}

bool IsOsmiumVirtualDisplay(CGDirectDisplayID id) {
    if (id == kCGNullDirectDisplay) return false;
    auto& reg = VirtualDisplays();
    std::lock_guard lock(reg.mutex);
    return reg.displayIds.find(id) != reg.displayIds.end();
}

bool ScreenIsLocked() {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session) return false;
    const auto value = CFDictionaryGetValue(session, CFSTR("CGSSessionScreenIsLocked"));
    const bool locked = value && CFGetTypeID(value) == CFBooleanGetTypeID() &&
        CFBooleanGetValue(static_cast<CFBooleanRef>(value));
    CFRelease(session);
    return locked;
}

std::optional<CGKeyCode> FindLockShortcutKey(TISInputSourceRef (*copyLayout)()) {
    const auto source = copyLayout();
    if (!source) return std::nullopt;
    const auto data = static_cast<CFDataRef>(TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData));
    std::optional<CGKeyCode> result;
    if (data) {
        const auto* layout = reinterpret_cast<const UCKeyboardLayout*>(CFDataGetBytePtr(data));
        const UInt32 keyboardType = LMGetKbdType();
        for (CGKeyCode key = 0; key < 128; ++key) {
            UInt32 deadKeyState = 0;
            UniCharCount length = 0;
            std::array<UniChar, 4> characters{};
            const auto status = UCKeyTranslate(layout, key, kUCKeyActionDown, cmdKey >> 8, keyboardType,
                kUCKeyTranslateNoDeadKeysMask, &deadKeyState, characters.size(), &length, characters.data());
            if (status == noErr && length == 1 && (characters[0] == 'q' || characters[0] == 'Q')) {
                result = key;
                break;
            }
        }
    }
    CFRelease(source);
    return result;
}

bool PostLockScreenShortcut() {
    if (ScreenIsLocked()) return true;
    if (!HasHostInputAccess()) return false;
    auto key = FindLockShortcutKey(TISCopyCurrentKeyboardLayoutInputSource);
    if (!key) key = FindLockShortcutKey(TISCopyCurrentASCIICapableKeyboardLayoutInputSource);
    if (!key) return false;

    const auto down = CGEventCreateKeyboardEvent(nullptr, *key, true);
    const auto up = CGEventCreateKeyboardEvent(nullptr, *key, false);
    const bool ready = down && up;
    if (ready) {
        for (const auto event : {down, up}) {
            CGEventSetFlags(event, kCGEventFlagMaskControl | kCGEventFlagMaskCommand);
            CGEventSetIntegerValueField(event, kCGEventSourceUserData, kRemoteInputTag);
            CGEventPost(kCGSessionEventTap, event);
        }
    }
    if (down) CFRelease(down);
    if (up) CFRelease(up);
    return ready;
}

bool DisplayUnavailable(CGDirectDisplayID id) {
    return id == kCGNullDirectDisplay || !CGDisplayIsOnline(id) || CGDisplayIsAsleep(id);
}

bool DisplaySupportsHdrOnMain(CGDirectDisplayID target) {
#if defined(__arm64__) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
    // ScreenCaptureKit only captures HDR on Apple Silicon with macOS 15 or later.
    if (@available(macOS 15.0, *)) {
        for (NSScreen* screen in NSScreen.screens) {
            NSNumber* num = screen.deviceDescription[@"NSScreenNumber"];
            if (num && static_cast<CGDirectDisplayID>(num.unsignedIntValue) == target) {
                return screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.0;
            }
        }
    }
#endif
    return false;
}

uint16_t QueryMacStandardCursorIdOnMain() {
    struct Entry {
        NSCursor* cursor;
        NSPoint hotSpot;
        NSData* tiff;
        uint16_t winId;
    };
    static const std::vector<Entry> table = [] {
        std::vector<Entry> items;
        auto add = [&items](NSCursor* c, uint16_t id) {
            if (!c) return;
            NSData* tiff = c.image.TIFFRepresentation;
            if (tiff) items.push_back({c, c.hotSpot, tiff, id});
        };
        add([NSCursor arrowCursor], 32512);
        add([NSCursor IBeamCursor], 32513);
        add([NSCursor IBeamCursorForVerticalLayout], 32513);
        add([NSCursor crosshairCursor], 32515);
        add([NSCursor pointingHandCursor], 32649);
        add([NSCursor resizeLeftRightCursor], 32644);
        add([NSCursor resizeLeftCursor], 32644);
        add([NSCursor resizeRightCursor], 32644);
        add([NSCursor resizeUpDownCursor], 32645);
        add([NSCursor resizeUpCursor], 32645);
        add([NSCursor resizeDownCursor], 32645);
        add([NSCursor operationNotAllowedCursor], 32648);
        add([NSCursor openHandCursor], 32646);
        add([NSCursor closedHandCursor], 32646);
        return items;
    }();
    NSCursor* cur = [NSCursor currentSystemCursor];
    if (!cur) return 32512;
    for (const auto& e : table) {
        if (cur == e.cursor) return e.winId;
    }
    const NSPoint hs = cur.hotSpot;
    NSData* tiff = nil;
    for (const auto& e : table) {
        if (std::abs(hs.x - e.hotSpot.x) > 0.5 || std::abs(hs.y - e.hotSpot.y) > 0.5) continue;
        if (!tiff) tiff = cur.image.TIFFRepresentation;
        if (tiff && [tiff isEqualToData:e.tiff]) return e.winId;
    }
    return 32512;
}
}

@interface OsmiumPrivacyScreen : NSObject
@property(nonatomic, readonly) NSSet<NSNumber*>* windowIDs;
- (BOOL)showWithWallpaper:(NSString*)path stopSession:(dispatch_block_t)stopSession;
- (void)hide;
@end

@implementation OsmiumPrivacyScreen {
    NSArray<NSPanel*>* _panels;
    NSSet<NSNumber*>* _coveredDisplayIDs;
    NSStatusItem* _statusItem;
    id _globalMonitor;
    id _localMonitor;
    id _screenObserver;
    id _sleepObserver;
    id _sessionObserver;
    dispatch_block_t _stopSession;
}

- (BOOL)showWithWallpaper:(NSString*)path stopSession:(dispatch_block_t)stopSession {
    NSArray<NSScreen*>* screens = NSScreen.screens;
    if (screens.count == 0) return NO;

    auto* targetScreens = [NSMutableArray<NSScreen*> arrayWithCapacity:screens.count];
    auto* coveredDisplays = [NSMutableSet<NSNumber*> setWithCapacity:screens.count];
    for (NSScreen* screen in screens) {
        NSNumber* num = screen.deviceDescription[@"NSScreenNumber"];
        CGDirectDisplayID did = num ? static_cast<CGDirectDisplayID>(num.unsignedIntValue) : kCGNullDirectDisplay;
        if (did != kCGNullDirectDisplay && IsOsmiumVirtualDisplay(did)) continue;
        [targetScreens addObject:screen];
        if (did != kCGNullDirectDisplay) [coveredDisplays addObject:@(did)];
    }
    if (targetScreens.count == 0) return NO;

    _stopSession = [stopSession copy];
    _coveredDisplayIDs = [coveredDisplays copy];
    _statusItem = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    if (!_statusItem.button) {
        [self hide];
        return NO;
    }
    _statusItem.button.title = @"隐私屏";
    NSMenu* menu = [[NSMenu alloc] init];
    NSMenuItem* disconnect = [menu addItemWithTitle:@"退出隐私屏并断开连接"
        action:@selector(disconnectSession:) keyEquivalent:@""];
    disconnect.target = self;
    _statusItem.menu = menu;

    BOOL (^isExitKey)(NSEvent*) = ^BOOL(NSEvent* event) {
        const auto modifiers = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
        const auto required = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift;
        CGEventRef cg = event.CGEvent;
        return event.keyCode == kVK_ANSI_P && (modifiers & (required | NSEventModifierFlagCommand)) == required &&
            (!cg || CGEventGetIntegerValueField(cg, kCGEventSourceUserData) != kRemoteInputTag);
    };
    _globalMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^(NSEvent* event) {
        if (isExitKey(event)) stopSession();
    }];
    _localMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent*(NSEvent* event) {
        if (!isExitKey(event)) return event;
        stopSession();
        return nil;
    }];
    NSSet<NSNumber*>* expectedDisplays = _coveredDisplayIDs;
    _screenObserver = [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) {
            auto* currentNonVirtual = [NSMutableSet<NSNumber*> set];
            for (NSScreen* screen in NSScreen.screens) {
                NSNumber* num = screen.deviceDescription[@"NSScreenNumber"];
                if (!num) continue;
                CGDirectDisplayID did = static_cast<CGDirectDisplayID>(num.unsignedIntValue);
                if (IsOsmiumVirtualDisplay(did)) continue;
                [currentNonVirtual addObject:@(did)];
            }
            bool allOnline = true;
            for (NSNumber* num in expectedDisplays) {
                if (!CGDisplayIsOnline(static_cast<CGDirectDisplayID>(num.unsignedIntValue))) {
                    allOnline = false;
                    break;
                }
            }
            // Ignore screen parameter notifications caused solely by plugging/unplugging Osmium virtual displays.
            if (allOnline && [currentNonVirtual isEqualToSet:expectedDisplays]) return;
            stopSession();
        }];
    auto* workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    _sleepObserver = [workspace addObserverForName:NSWorkspaceWillSleepNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) { stopSession(); }];
    _sessionObserver = [workspace addObserverForName:NSWorkspaceSessionDidResignActiveNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) { stopSession(); }];

    NSImage* image = path.length ? [[NSImage alloc] initWithContentsOfFile:path] : nil;
    auto* panels = [NSMutableArray<NSPanel*> arrayWithCapacity:targetScreens.count];
    auto* ids = [NSMutableSet<NSNumber*> setWithCapacity:targetScreens.count];
    for (NSScreen* screen in targetScreens) {
        auto* panel = [[NSPanel alloc] initWithContentRect:screen.frame
            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
            backing:NSBackingStoreBuffered defer:NO];
        panel.backgroundColor = NSColor.blackColor;
        panel.opaque = YES;
        panel.hasShadow = NO;
        panel.hidesOnDeactivate = NO;
        panel.ignoresMouseEvents = YES;
        panel.level = NSMainMenuWindowLevel - 1;
        panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
            NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorIgnoresCycle;
        [panel setFrame:screen.frame display:NO];
        if (image) {
            auto* view = [[NSImageView alloc] initWithFrame:panel.contentView.bounds];
            view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            view.imageScaling = NSImageScaleProportionallyUpOrDown;
            view.image = image;
            [panel.contentView addSubview:view];
        }
        [panel orderFrontRegardless];
        [panels addObject:panel];
        [ids addObject:@(panel.windowNumber)];
    }
    _panels = [panels copy];
    _windowIDs = [ids copy];
    return YES;
}

- (void)disconnectSession:(id)sender {
    if (_stopSession) _stopSession();
}

- (void)hide {
    for (NSPanel* panel in _panels) [panel orderOut:nil];
    _panels = nil;
    _coveredDisplayIDs = nil;
    if (_statusItem) [NSStatusBar.systemStatusBar removeStatusItem:_statusItem];
    _statusItem = nil;
    if (_globalMonitor) [NSEvent removeMonitor:_globalMonitor];
    if (_localMonitor) [NSEvent removeMonitor:_localMonitor];
    if (_screenObserver) [NSNotificationCenter.defaultCenter removeObserver:_screenObserver];
    auto* workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    if (_sleepObserver) [workspace removeObserver:_sleepObserver];
    if (_sessionObserver) [workspace removeObserver:_sessionObserver];
    _globalMonitor = _localMonitor = _screenObserver = _sleepObserver = _sessionObserver = nil;
    _stopSession = nil;
}
@end

namespace {
using Type = proto::AppPacketType;

bool SameTag(const uint8_t* a, const uint8_t* b) {
    unsigned diff = 0;
    for (size_t i = 0; i < 32; ++i) diff |= a[i] ^ b[i];
    return diff == 0;
}

void ReplyAuth(MobileTransport& t, bool accept) {
    proto::AuthResponsePayload response{};
    response.hdr.flags = accept ? (proto::kPeerCapVideoFec | proto::kPeerCapInputStateSync |
        proto::kPeerCapP2pUpgrade | proto::kPeerCapAdaptiveRoute | proto::kPeerCapPersistentRoutes |
        proto::kPeerCapDirectRecovery) : 0;
    response.accepted = accept;
    response.errorCode = accept ? 0 : 403;
    std::strcpy(response.message, accept ? "Authenticated" : "Invalid remote access code");
    t.SendEncrypted(Type::AuthResponse, &response, sizeof(response));
    if (accept && t.GetRoute() != static_cast<int>(TransportRoute::CloudRelay))
        t.SendEncrypted(Type::AuthResponse, &response, sizeof(response));
}

// Reed-Solomon FEC layout for one encoded frame, mirroring the Windows engine.
struct FecFramePlan {
    struct Block {
        uint16_t start = 0;
        uint8_t dataCount = 0;
        uint8_t parityCount = 0;
    };
    std::vector<Block> blocks;
    std::vector<uint8_t> parity;
    size_t shardBytes = 0;
    size_t parityTotal = 0;
};

int ComputeFecPercent(bool isLanRoute, uint32_t lossPermille, bool isKeyFrame = true, int32_t congLevel = 0) {
    const int loss = static_cast<int>(std::min<uint32_t>(lossPermille, 1000U));
    if (isLanRoute) return std::clamp(10 + (loss * 2) / 10, 10, 40);
    if (isKeyFrame) return std::clamp(20 + (loss * 25) / 100, 20, 45);
    if (congLevel >= 2) return std::clamp(12 + (loss * 8) / 100, 12, 20);
    if (congLevel == 1) return std::clamp(15 + (loss * 10) / 100, 15, 25);
    return std::clamp(15 + (loss * 2) / 10, 15, 35);
}

void BuildFecParity(const std::vector<uint8_t>& frame, size_t totalChunks, size_t shardBytes, int percent,
    int minParity, FecFramePlan& plan, std::vector<uint8_t>& padScratch) {
    constexpr size_t kFecMaxBlockData = 120;
    plan.blocks.clear();
    plan.shardBytes = shardBytes;
    plan.parityTotal = 0;
    if (totalChunks == 0 || shardBytes == 0) return;

    const size_t blockCount = (totalChunks + kFecMaxBlockData - 1) / kFecMaxBlockData;
    const size_t base = totalChunks / blockCount;
    const size_t rem = totalChunks % blockCount;
    size_t start = 0;
    for (size_t b = 0; b < blockCount; ++b) {
        const int k = static_cast<int>(base + (b < rem ? 1 : 0));
        const int m = std::min(std::max(minParity, (k * percent + 99) / 100),
            osmium::fec::kMaxBlockShards - k);
        plan.blocks.push_back({static_cast<uint16_t>(start), static_cast<uint8_t>(k),
            static_cast<uint8_t>(m)});
        plan.parityTotal += static_cast<size_t>(m);
        start += static_cast<size_t>(k);
    }
    plan.parity.resize(plan.parityTotal * shardBytes);

    const size_t lastIdx = totalChunks - 1;
    const size_t lastLen = frame.size() - lastIdx * shardBytes;
    const bool padLast = lastLen < shardBytes;
    if (padLast) {
        padScratch.assign(shardBytes, 0);
        std::memcpy(padScratch.data(), frame.data() + lastIdx * shardBytes, lastLen);
    }

    const uint8_t* dataPtrs[osmium::fec::kMaxBlockShards];
    uint8_t* parityPtrs[osmium::fec::kMaxBlockShards];
    size_t parityOffset = 0;
    for (const auto& blk : plan.blocks) {
        for (int i = 0; i < blk.dataCount; ++i) {
            const size_t ci = static_cast<size_t>(blk.start) + static_cast<size_t>(i);
            dataPtrs[i] = (padLast && ci == lastIdx) ? padScratch.data() : frame.data() + ci * shardBytes;
        }
        for (int j = 0; j < blk.parityCount; ++j) {
            parityPtrs[j] = plan.parity.data() + (parityOffset + static_cast<size_t>(j)) * shardBytes;
        }
        osmium::fec::Encode(dataPtrs, blk.dataCount, parityPtrs, blk.parityCount, shardBytes);
        parityOffset += blk.parityCount;
    }
}

// Translate Windows virtual keys on the shared wire protocol to Mac hardware codes.
int MacKey(uint16_t vk, bool extended) {
    constexpr int letters[] = {0, 11, 8, 2, 14, 3, 5, 4, 34, 38, 40, 37, 46, 45, 31, 35, 12, 15, 1, 17, 32, 9, 13, 7, 16, 6};
    constexpr int digits[] = {29, 18, 19, 20, 21, 23, 22, 26, 28, 25};
    constexpr int keypad[] = {82, 83, 84, 85, 86, 87, 88, 89, 91, 92};
    constexpr int functions[] = {122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111};
    if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
    if (vk >= '0' && vk <= '9') return digits[vk - '0'];
    if (vk >= 0x60 && vk <= 0x69) return keypad[vk - 0x60];
    if (vk >= 0x70 && vk <= 0x7b) return functions[vk - 0x70];
    switch (vk) {
    case 0x08: return kVK_Delete;
    case 0x09: return kVK_Tab;
    case 0x0d: return extended ? kVK_ANSI_KeypadEnter : kVK_Return;
    case 0x10: case 0xa0: return kVK_Shift;
    case 0xa1: return kVK_RightShift;
    case 0x11: return extended ? kVK_RightControl : kVK_Control;
    case 0xa2: return kVK_Control;
    case 0xa3: return kVK_RightControl;
    case 0x12: return extended ? kVK_RightOption : kVK_Option;
    case 0xa4: return kVK_Option;
    case 0xa5: return kVK_RightOption;
    case 0x14: return kVK_CapsLock;
    case 0x1b: return kVK_Escape;
    case 0x20: return kVK_Space;
    case 0x21: return kVK_PageUp;
    case 0x22: return kVK_PageDown;
    case 0x23: return kVK_End;
    case 0x24: return kVK_Home;
    case 0x25: return kVK_LeftArrow;
    case 0x26: return kVK_UpArrow;
    case 0x27: return kVK_RightArrow;
    case 0x28: return kVK_DownArrow;
    case 0x2e: return kVK_ForwardDelete;
    case 0x5b: return kVK_Command;
    case 0x5c: return kVK_RightCommand;
    case 0x6a: return kVK_ANSI_KeypadMultiply;
    case 0x6b: return kVK_ANSI_KeypadPlus;
    case 0x6d: return kVK_ANSI_KeypadMinus;
    case 0x6e: return kVK_ANSI_KeypadDecimal;
    case 0x6f: return kVK_ANSI_KeypadDivide;
    case 0xba: return kVK_ANSI_Semicolon;
    case 0xbb: return kVK_ANSI_Equal;
    case 0xbc: return kVK_ANSI_Comma;
    case 0xbd: return kVK_ANSI_Minus;
    case 0xbe: return kVK_ANSI_Period;
    case 0xbf: return kVK_ANSI_Slash;
    case 0xc0: return kVK_ANSI_Grave;
    case 0xdb: return kVK_ANSI_LeftBracket;
    case 0xdc: return kVK_ANSI_Backslash;
    case 0xdd: return kVK_ANSI_RightBracket;
    case 0xde: return kVK_ANSI_Quote;
    default: return -1;
    }
}

struct MouseTypes { CGEventType down, up, drag; CGMouseButton button; };
constexpr MouseTypes mouse[] = {
    {kCGEventLeftMouseDown, kCGEventLeftMouseUp, kCGEventLeftMouseDragged, kCGMouseButtonLeft},
    {kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged, kCGMouseButtonCenter},
    {kCGEventRightMouseDown, kCGEventRightMouseUp, kCGEventRightMouseDragged, kCGMouseButtonRight},
    {kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged, static_cast<CGMouseButton>(3)},
    {kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged, static_cast<CGMouseButton>(4)},
};

class SpeakerMute {
public:
    ~SpeakerMute() { Restore(); }

    void SetRequested(bool requested, bool available) {
        requested_ = requested;
        if (!requested) Restore();
        Refresh(available, requested);
    }

    void Refresh(bool available, bool retry = false) {
        const auto output = available ? DefaultOutput() : kAudioObjectUnknown;
        const bool changed = output != output_;
        if (changed) {
            Restore();
            output_ = output;
        }
        UInt32 muted = 0;
        const bool readable = ReadMute(output_, muted);
        supported_ = readable && IsSettable(output_);
        if (readable && muted == 0) {
            owned_ = requested_ && supported_ && (changed || retry) && WriteMute(output_, 1);
            muted = owned_ ? 1 : 0;
        }
        active_ = requested_ && readable && muted != 0;
    }

    void Restore() {
        if (owned_) {
            UInt32 muted = 0;
            if (ReadMute(output_, muted) && muted != 0) WriteMute(output_, 0);
        }
        owned_ = false;
        active_ = false;
    }

    bool supported() const { return supported_; }
    bool active() const { return active_; }

private:
    static constexpr AudioObjectPropertyAddress kMute = {
        kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain,
    };

    static AudioDeviceID DefaultOutput() {
        constexpr AudioObjectPropertyAddress address = {
            kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
        };
        AudioDeviceID device = kAudioObjectUnknown;
        UInt32 size = sizeof(device);
        return AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, &device) == noErr
            ? device : kAudioObjectUnknown;
    }

    static bool IsSettable(AudioDeviceID device) {
        Boolean settable = false;
        return AudioObjectIsPropertySettable(device, &kMute, &settable) == noErr && settable;
    }

    static bool ReadMute(AudioDeviceID device, UInt32& muted) {
        UInt32 size = sizeof(muted);
        return device != kAudioObjectUnknown &&
            AudioObjectGetPropertyData(device, &kMute, 0, nullptr, &size, &muted) == noErr;
    }

    static bool WriteMute(AudioDeviceID device, UInt32 muted) {
        return AudioObjectSetPropertyData(device, &kMute, 0, nullptr, sizeof(muted), &muted) == noErr;
    }

    AudioDeviceID output_ = kAudioObjectUnknown;
    bool requested_ = false;
    bool owned_ = false;
    bool supported_ = false;
    bool active_ = false;
};

constexpr int32_t kHostFixedFrameRateFlag = 1 << 4;

struct CaptureConfig {
    int displayIndex, maxWidth, maxHeight, maxFps, maxBitrate, codec, encoder, udpVideoMtu;
    bool fixedFrameRate;
};

struct DesktopPairSize {
    std::array<int, 2> width;
    std::array<int, 2> height;
    int CanvasWidth() const { return width[0] + width[1]; }
    int CanvasHeight() const { return std::max(height[0], height[1]); }
    bool operator==(const DesktopPairSize&) const = default;
};

DesktopPairSize ReadDesktopPairSize(const std::vector<CGDirectDisplayID>& displays) {
    DesktopPairSize pair{};
    if (displays.size() != 2) return pair;
    for (size_t i = 0; i < displays.size(); ++i) {
        const auto mode = ReadDisplayMode(displays[i]);
        pair.width[i] = std::clamp(mode.width, 0, video::kMaxStreamWidth);
        pair.height[i] = std::clamp(mode.height, 0, video::kMaxStreamWidth);
    }
    return pair;
}

struct Host {
    MobileTransport& transport;
    const bool viewOnly;
    bool OnRelay() const { return transport.GetRoute() == static_cast<int>(TransportRoute::CloudRelay); }
    std::vector<CGDirectDisplayID> displays;
    int activeDisplay = 0;
    uint32_t desktopPairRequestId = 0;
    bool desktopPairRequested = false;
    std::atomic<bool> desktopPairActive{false};
    DesktopPairSize desktopPairSize{};
    DesktopPairSize desktopPairCaptureSize{};
    std::array<CVPixelBufferRef, 2> desktopPairFrames{};
    CVPixelBufferPoolRef desktopPairPool = nullptr;
    uint64_t lastDesktopPairFrameUs = 0;
    const CaptureConfig config;
    CGDirectDisplayID display = kCGNullDirectDisplay;
    CGRect bounds = CGDisplayBounds(display);
    bool reconfigure = false;
    bool trackTextFocus = false;
    uint64_t lastFocusCheck = 0;
    std::atomic<bool> screenLocked{ScreenIsLocked()};
    uint64_t lastLockCheck = 0;
    struct CursorShapeState {
        std::atomic<uint16_t> shapeId{32512};
        std::atomic<bool> inFlight{false};
    };
    const std::shared_ptr<CursorShapeState> cursorShape = std::make_shared<CursorShapeState>();
    uint64_t lastCursorCheck = 0;
    uint16_t lastSentCursorShape = 0xFFFF;
    uint16_t focusSerial = 0;
    AXUIElementRef focusedText = nullptr;
    const bool allowCursor;
    const bool captureAudio;
    const bool allowPrivacyScreen;
    const bool isExtendedDisplay;
    const CGDirectDisplayID targetDisplayId;
    NSString* const privacyWallpaper;
    bool privacyRequested = false;
    OsmiumPrivacyScreen* privacyScreen = nil;
    const std::shared_ptr<std::atomic<bool>> stopFromPrivacy = std::make_shared<std::atomic<bool>>(false);
    bool showCursor;
    bool hostHdrEnabled = false;
    bool hdrActive = false;
    bool hdrFallback = false;
    std::atomic<bool> hdrCaptureMismatch{false};
    bool lowLatencyActive = false;
    bool lowLatencyFallback = false;
    proto::AuthRequestPayload profile;
    std::array<int, 256> keys;
    std::mutex gamepadMutex;
    std::array<std::vector<uint8_t>, 4> gamepadReports;
    std::array<bool, std::size(mouse)> buttons{};
    std::array<int, std::size(mouse)> clickCount{};
    std::array<uint64_t, std::size(mouse)> lastClick{};
    std::array<CGPoint, std::size(mouse)> clickAt{};
    uint16_t lastAction = 0;
    uint64_t lastKeyRequest = 0;
    CGEventSourceRef source = CGEventSourceCreate(kCGEventSourceStatePrivate);
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<int32_t> status{0}; // starting, streaming, ended (-1), capture error (-2)
    std::atomic<bool> hasCaptureFrame{false};
    std::atomic<bool> forceKey{true};
    dispatch_queue_t samples = dispatch_queue_create("osmium.host.capture",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    dispatch_queue_t audioSamples = dispatch_queue_create("osmium.host.audio", DISPATCH_QUEUE_SERIAL);
    std::atomic<MobileTransport*> audioTransport{nullptr};
    osmium::audio::AdaptiveAudioEncoding audioEncoding{128};
    std::atomic<bool> audioMuted{false};
    SpeakerMute speakerMute;
    uint16_t lastVirtualAudioAction = 0;
    AndroidAudioEngine micPlayback;
    OpusEncoder* audioEncoder = nullptr;
    static constexpr int audioFrameSize = 960;
    std::array<float, audioFrameSize * 2> audioFrame{};
    int audioUsed = 0;
    uint64_t audioCaptureUs = 0;
    bool audioStreamStart = true;
    uint32_t audioSequence = 0;
    osmium::audio::PreviousOpusFrame audioPrevious;
    VTCompressionSessionRef encoder = nullptr;
    CVPixelBufferRef lastImage = nullptr; // sample queue only
    CMTime lastPts = kCMTimeInvalid;
    CMTime pendingPts = kCMTimeInvalid;
    bool hasPendingFrame = false; // sample queue only
    // [osmium-diag] read from defaults per capture session (upstream: static constexpr int = 2).
    std::atomic<int> maxEncodesInFlight{2};
    std::atomic<int> encodesInFlight{0};
    // [osmium-diag] temporary per-second capture/encode/send statistics, dev branch only.
    struct DiagFrame {
        uint64_t encodeStartUs = 0;
        uint64_t displayMach = 0;
        uint64_t deliverMach = 0;
        uint64_t encodeStartMach = 0;
    };
    std::atomic<int> diagCap{0}, diagEnc{0}, diagDrop{0}, diagOut{0};
    std::atomic<int64_t> diagCapLagSum{0}, diagCapLagMax{0}, diagEncSum{0}, diagEncMax{0}, diagSentSum{0}, diagSentMax{0};
    std::atomic<uint64_t> diagLastLogMs{0};
    uint64_t diagDisplayMach = 0; // sample queue only: SCK display time of lastImage
    uint64_t diagDeliverMach = 0; // sample queue only: when SCK delivered lastImage
    std::atomic<uint64_t> diagLastSentMach{0};
    static int64_t DiagMachUs(uint64_t mach) {
        static const mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return t; }();
        return static_cast<int64_t>(mach * tb.numer / tb.denom / 1000);
    }
    static void DiagMax(std::atomic<int64_t>& slot, int64_t v) {
        for (int64_t m = slot.load(); v > m && !slot.compare_exchange_weak(m, v);) {}
    }
    void DiagFrameDone(const DiagFrame* d, uint64_t callbackUs, bool sent) {
        if (d) {
            const int64_t enc = static_cast<int64_t>(callbackUs - d->encodeStartUs);
            diagEncSum.fetch_add(enc);
            DiagMax(diagEncMax, enc);
            if (sent) {
                // [osmium-diag] per-frame mach timestamps (us) for sparse frames; the closed-loop latency test joins them with the target's present time.
                const uint64_t nowMach = mach_absolute_time();
                const uint64_t prevMach = diagLastSentMach.exchange(nowMach);
                if (DiagMachUs(nowMach) - DiagMachUs(prevMach) > 50000) {
                    NSLog(@"[osmium-diag] frame display=%lld deliver=%lld encstart=%lld sent=%lld",
                        DiagMachUs(d->displayMach), DiagMachUs(d->deliverMach), DiagMachUs(d->encodeStartMach), DiagMachUs(nowMach));
                }
            }
            if (sent && d->displayMach) {
                const int64_t lag = DiagMachUs(mach_absolute_time()) - DiagMachUs(d->displayMach);
                diagSentSum.fetch_add(lag);
                DiagMax(diagSentMax, lag);
            }
        }
        if (sent) diagOut.fetch_add(1);
        const uint64_t nowMs = MobileTransport::NowMillis();
        uint64_t last = diagLastLogMs.load();
        if (nowMs - last < 1000 || !diagLastLogMs.compare_exchange_strong(last, nowMs)) return;
        const int cap = diagCap.exchange(0), enc = diagEnc.exchange(0), out = diagOut.exchange(0);
        NSLog(@"[osmium-diag] cap=%d enc=%d drop=%d out=%d enc_avg=%.1f enc_max=%.1f caplag_avg=%.1f caplag_max=%.1f "
               "sent_avg=%.1f sent_max=%.1f %dx%d kbps=%d inflight=%d",
            cap, enc, diagDrop.exchange(0), out,
            enc ? diagEncSum.exchange(0) / 1000.0 / enc : 0.0, diagEncMax.exchange(0) / 1000.0,
            cap ? diagCapLagSum.exchange(0) / 1000.0 / cap : 0.0, diagCapLagMax.exchange(0) / 1000.0,
            out ? diagSentSum.exchange(0) / 1000.0 / out : 0.0, diagSentMax.exchange(0) / 1000.0,
            width, height, pathBitrate, maxEncodesInFlight.load());
    }
    std::atomic<int> emptyOutputs{0};
    std::atomic<bool> pendingEncode{false};
    std::atomic<bool> encoderClosing{false};
    std::mutex frameMutex;
    std::mutex auxMutex;
    std::deque<std::vector<uint8_t>> auxPackets;
    // Last sent keyframe kept for NACK-driven chunk repair.
    struct CachedKeyFrame {
        uint32_t frameId = 0;
        uint8_t codecId = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint8_t colorFlags = 0;
        uint64_t captureTimeUs = 0;
        size_t maxChunkPayload = 0;
        uint16_t totalChunks = 0;
        uint32_t totalRetransmittedChunks = 0;
        std::vector<uint8_t> data;
    };
    std::mutex keyCacheMutex;
    CachedKeyFrame lastKeyCache;
    dispatch_queue_t nackQueue = dispatch_queue_create("osmium.host.nack", DISPATCH_QUEUE_SERIAL);
    uint32_t frame = 0;
    int width = 0, height = 0, fps = 0;
    std::atomic<int> bitrate{0};
    bool encoderUsesRelay = false;
    int routeAtEncode = 0;
    int pathBitrate = 0;
    video::VideoBitrateProbe bitrateProbe;
    uint64_t lastBitrateChange = 0;
    uint64_t lastAppliedFeedbackMs = 0;
    uint32_t pathBaselineRttMs = 0;
    uint64_t lastTrafficMs = 0;
    std::atomic<uint64_t> sentVideoBytes{0};
    std::atomic<uint64_t> lastVideoSendFailureMs{0};
    std::atomic<uint64_t> lastPeerFeedbackMs{0};
    std::atomic<uint8_t> lastPeerLossSteps{0};
    std::atomic<uint16_t> lastPeerRttMs{0};
    std::atomic<bool> clientSupportsFec{false};
    std::atomic<int> updatedBitrateLimit{0};
    CMVideoCodecType codec = kCMVideoCodecType_H264;
    static constexpr size_t auxCapacity = 2048;
    // Eight file streams can each have up to 1024 blocks in flight.
    static constexpr size_t maxQueuedAuxPackets = 12 * 1024;

    Host(MobileTransport& t, bool view, bool cursor, bool audio, const proto::AuthRequestPayload& p,
         CaptureConfig limits, bool allowPrivacy, NSString* wallpaper,
         bool extendedDisplay = false, CGDirectDisplayID targetDisplay = kCGNullDirectDisplay)
        : transport(t), viewOnly(view), config(limits), display(extendedDisplay ? targetDisplay : kCGNullDirectDisplay),
          allowCursor(cursor), captureAudio(audio && !extendedDisplay),
          allowPrivacyScreen(allowPrivacy && !view && !extendedDisplay),
          isExtendedDisplay(extendedDisplay), targetDisplayId(targetDisplay),
          privacyWallpaper(extendedDisplay ? nil : wallpaper), showCursor(cursor), profile(p) {
        keys.fill(-1);
        clientSupportsFec.store((profile.hdr.flags & proto::kPeerCapVideoFec) != 0);
        // Tag via the source, not per event: once kCGEventSourceUserData is set on an event it cannot be
        // overwritten, which breaks tools that re-post copies with their own tag (e.g. Mos smooth scrolling).
        if (source) CGEventSourceSetUserData(source, kRemoteInputTag);
    }
    ~Host() {
        stop.store(true);
        if (worker.joinable()) worker.join();
        dispatch_sync(samples, ^{});
        dispatch_sync(nackQueue, ^{});
        if (audioEncoder) opus_encoder_destroy(audioEncoder);
        mbedtls_platform_zeroize(profile.authTag, sizeof(profile.authTag));
        if (source) CFRelease(source);
        if (focusedText) CFRelease(focusedText);
    }

    bool Stopping() const { return stop.load() || stopFromPrivacy->load() || transport.IsHostCancelled(); }
    bool HasCapturePermission() const { return CGPreflightScreenCaptureAccess() && (viewOnly || HasHostInputAccess()); }
    bool PollCaptureWait(std::vector<uint8_t>& packet);
    void Run();
    CaptureResult RunCapture(uint64_t& recoveryDeadline);
    bool ShowPrivacyScreen();
    void HidePrivacyScreen();
    void ResetEncoder();
    bool SetupEncoder();
    void ResetBitratePath(int route, uint64_t now);
    int VideoBitrateLimit(int requested, bool relay) const;
    void OnSample(CMSampleBufferRef sample);
    void OnDesktopPairSample(CMSampleBufferRef sample, int index);
    void AcceptVideoFrame(CVPixelBufferRef image, CMTime pts);
    bool CanStreamDesktopPair() const;
    void OnAudioSample(CMSampleBufferRef sample);
    void ProcessAudio(MobileTransport& channel, const std::vector<uint8_t>& packet);
    void Encode(CVPixelBufferRef image, CMTime pts);
    void SendFrame(CMSampleBufferRef sample);
    void Process(const std::vector<uint8_t>& packet);
    void SendStatus();
    bool CanMuteSpeaker() const {
        auto* audio = audioTransport.load();
        const bool audioReady = (audio && audio->IsConnected()) || transport.IsConnected();
        return !viewOnly && captureAudio && audioReady;
    }
    void SendTextFocus();
    void Gamepad(const proto::InputGamepadPayload& input);
    void Key(uint16_t vk, bool down, bool extended = false);
    void Button(size_t i, bool down, CGPoint pos);
    void ReleaseInput();

    void Post(CGEventRef event, bool modifiers = true) const {
        if (!event) return;
        CGEventFlags flags = 0;
        if (modifiers) for (int key : keys) {
            switch (key) {
            case kVK_Shift: flags |= kCGEventFlagMaskShift | NX_DEVICELSHIFTKEYMASK; break;
            case kVK_RightShift: flags |= kCGEventFlagMaskShift | NX_DEVICERSHIFTKEYMASK; break;
            case kVK_Command: flags |= kCGEventFlagMaskCommand | NX_DEVICELCMDKEYMASK; break;
            case kVK_RightCommand: flags |= kCGEventFlagMaskCommand | NX_DEVICERCMDKEYMASK; break;
            case kVK_Option: flags |= kCGEventFlagMaskAlternate | NX_DEVICELALTKEYMASK; break;
            case kVK_RightOption: flags |= kCGEventFlagMaskAlternate | NX_DEVICERALTKEYMASK; break;
            case kVK_Control: flags |= kCGEventFlagMaskControl | NX_DEVICELCTLKEYMASK; break;
            case kVK_RightControl: flags |= kCGEventFlagMaskControl | NX_DEVICERCTLKEYMASK; break;
            default: break;
            }
        }
        CGEventSetFlags(event, flags);
        // The lock screen's password field ignores session-level events; inject at the HID level there.
        CGEventPost(screenLocked.load() ? kCGHIDEventTap : kCGSessionEventTap, event);
        CFRelease(event);
    }
    CGPoint Cursor() const {
        auto event = CGEventCreate(source);
        if (!event) return bounds.origin;
        auto point = CGEventGetLocation(event);
        CFRelease(event);
        return point;
    }
};
}

API_AVAILABLE(macos(12.3))
@interface OsmiumCaptureOutput : NSObject <SCStreamOutput, SCStreamDelegate>
@property(atomic, assign) Host* host;
@property(atomic, strong) NSError* captureError;
@property(nonatomic) int desktopPairIndex;
@end

@implementation OsmiumCaptureOutput
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    if (auto* host = self.host) {
        if (type == SCStreamOutputTypeScreen) {
            if (self.desktopPairIndex >= 0) host->OnDesktopPairSample(sample, self.desktopPairIndex);
            else host->OnSample(sample);
        }
        if (@available(macOS 13.0, *)) {
            if (type == SCStreamOutputTypeAudio) host->OnAudioSample(sample);
        }
    }
}
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    self.captureError = error;
}
@end

namespace {
bool Host::PollCaptureWait(std::vector<uint8_t>& packet) {
    const int received = transport.ReceiveEncrypted(packet, 25);
    if (received < 0) {
        stop.store(true);
        return false;
    }
    if (received > 0 && packet.size() >= sizeof(proto::AppPacketHeader)) {
        const auto type = static_cast<Type>(packet.front());
        if (type == Type::Ping || type == Type::AuthRequest || type == Type::Disconnect) Process(packet);
    }
    return !Stopping();
}

void Host::Run() {
    IOPMAssertionID displayActivity = kIOPMNullAssertionID;
    uint64_t recoveryDeadline = 0;
    const auto wakeDisplay = [&] {
        IOPMAssertionDeclareUserActivity(CFSTR("Osmium Remote Session"), kIOPMUserActiveLocal, &displayActivity);
    };
    if (@available(macOS 12.3, *)) {
        if (!isExtendedDisplay && (screenLocked.load() || DisplayUnavailable(CGMainDisplayID()))) {
            wakeDisplay();
            recoveryDeadline = MobileTransport::NowMillis() + kCaptureRecoveryMs;
        }
        std::vector<uint8_t> packet;
        while (!Stopping()) {
            @autoreleasepool {
                reconfigure = false;
                const auto result = RunCapture(recoveryDeadline);
                if (result == CaptureResult::Ended || Stopping()) break;
                if (result == CaptureResult::Reconfigure) continue;
                if (result == CaptureResult::Failed || !HasCapturePermission()) {
                    status.store(-2);
                    break;
                }
                if (recoveryDeadline == 0) {
                    ReleaseInput();
                    wakeDisplay();
                    recoveryDeadline = MobileTransport::NowMillis() + kCaptureRecoveryMs;
                }
                const auto now = MobileTransport::NowMillis();
                if (now >= recoveryDeadline) {
                    status.store(-2);
                    break;
                }
                const auto retryAt = std::min(recoveryDeadline, now + 250);
                while (!Stopping() && MobileTransport::NowMillis() < retryAt && PollCaptureWait(packet)) {}
            }
        }
    } else {
        status.store(-2);
    }
    if (displayActivity != kIOPMNullAssertionID) IOPMAssertionRelease(displayActivity);
    stop.store(true);
    ReleaseInput();
    speakerMute.Restore();
    HidePrivacyScreen();
    if (status.load() != -2) status.store(-1);
}

void Host::ReleaseInput() {
    for (uint16_t vk = 0; vk < keys.size(); ++vk) Key(vk, false);
    for (size_t i = 0; i < buttons.size(); ++i) if (buttons[i]) Button(i, false, Cursor());
}

bool Host::ShowPrivacyScreen() {
    const auto localStop = stopFromPrivacy;
    NSString* wallpaper = privacyWallpaper;
    __block OsmiumPrivacyScreen* screen = nil;
    dispatch_sync(dispatch_get_main_queue(), ^{
        auto* overlay = [OsmiumPrivacyScreen new];
        if ([overlay showWithWallpaper:wallpaper stopSession:^{ localStop->store(true); }]) screen = overlay;
    });
    privacyScreen = screen;
    return screen != nil;
}

void Host::HidePrivacyScreen() {
    if (!privacyScreen) return;
    auto* overlay = privacyScreen;
    dispatch_sync(dispatch_get_main_queue(), ^{ [overlay hide]; });
    privacyScreen = nil;
}

CaptureResult Host::RunCapture(uint64_t& recoveryDeadline) {
    if (@available(macOS 12.3, *)) {
        const auto captureFailure = [&](NSError* error) {
            if (Stopping()) return CaptureResult::Ended;
            const bool captureError = [error.domain isEqualToString:SCStreamErrorDomain];
            if (captureError && error.code == SCStreamErrorUserStopped) return CaptureResult::Ended;
            if ((captureError && (error.code == SCStreamErrorUserDeclined || error.code == SCStreamErrorMissingEntitlements)) ||
                !HasCapturePermission()) return CaptureResult::Failed;
            bool stoppedBySystem = false;
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
            if (@available(macOS 15.0, *)) {
                stoppedBySystem = captureError && error.code == SCStreamErrorSystemStoppedStream;
            }
#endif
            const auto target = display == kCGNullDirectDisplay ? CGMainDisplayID() : display;
            if (!isExtendedDisplay && (recoveryDeadline != 0 || ScreenIsLocked() ||
                DisplayUnavailable(target) || stoppedBySystem)) return CaptureResult::Interrupted;
            return CaptureResult::Failed;
        };
        const auto wait = [&](dispatch_semaphore_t signal) {
            const auto timeout = MobileTransport::NowMillis() + 5000;
            const auto deadline = recoveryDeadline == 0 ? timeout : std::min(timeout, recoveryDeadline);
            std::vector<uint8_t> packet;
            while (!Stopping() && MobileTransport::NowMillis() < deadline) {
                if (recoveryDeadline == 0) {
                    if (dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) == 0)
                        return true;
                } else {
                    if (dispatch_semaphore_wait(signal, DISPATCH_TIME_NOW) == 0) return true;
                    if (!PollCaptureWait(packet)) break;
                }
            }
            return false;
        };
        screenLocked.store(ScreenIsLocked());
        // Remove the local overlays before switching back to an unfiltered stream.
        if (!privacyRequested) HidePrivacyScreen();
        __block SCShareableContent* content = nil;
        SCDisplay* selected = nil;
        if (isExtendedDisplay && targetDisplayId != kCGNullDirectDisplay) {
            for (int attempt = 0; attempt < 30 && !Stopping(); ++attempt) {
                auto ready = dispatch_semaphore_create(0);
                __block SCShareableContent* fetched = nil;
                [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
                    completionHandler:^(SCShareableContent* result, NSError*) {
                        fetched = result;
                        dispatch_semaphore_signal(ready);
                    }];
                if (!wait(ready)) break;
                content = fetched;
                for (SCDisplay* screen in content.displays) {
                    if (screen.displayID == targetDisplayId) {
                        selected = screen;
                        break;
                    }
                }
                if (selected) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
            if (!selected) {
                return captureFailure(nil);
            }
            displays.clear();
            displays.push_back(targetDisplayId);
            display = targetDisplayId;
            activeDisplay = 0;
        } else {
            auto ready = dispatch_semaphore_create(0);
            __block NSError* contentError = nil;
            [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:!privacyRequested
                completionHandler:^(SCShareableContent* result, NSError* error) {
                    content = result;
                    contentError = error;
                    dispatch_semaphore_signal(ready);
                }];
            if (!wait(ready)) return captureFailure(nil);
            if (!content.displays.count) return captureFailure(contentError);
            displays.clear();
            const auto primary = CGMainDisplayID();
            for (SCDisplay* screen in content.displays) displays.push_back(screen.displayID);
            std::sort(displays.begin(), displays.end(), [primary](auto a, auto b) {
                if (a == b) return false;
                if (a == primary || b == primary) return a == primary;
                const auto lhs = CGDisplayBounds(a).origin, rhs = CGDisplayBounds(b).origin;
                if (lhs.x != rhs.x) return lhs.x < rhs.x;
                if (lhs.y != rhs.y) return lhs.y < rhs.y;
                return a < b;
            });
            if (display == kCGNullDirectDisplay && config.displayIndex >= 0 &&
                static_cast<size_t>(config.displayIndex) < displays.size()) {
                display = displays[config.displayIndex];
            }
            if (std::find(displays.begin(), displays.end(), display) == displays.end()) display = displays.front();
            for (SCDisplay* screen in content.displays)
                if (screen.displayID == display) { selected = screen; break; }
            activeDisplay = static_cast<int>(std::find(displays.begin(), displays.end(), display) - displays.begin());
        }
        bounds = CGDisplayBounds(display);
        desktopPairSize = ReadDesktopPairSize(displays);
        const bool paired = desktopPairRequested && CanStreamDesktopPair();
        if (!paired) desktopPairRequested = false;
        desktopPairActive.store(paired);
        SCDisplay* secondary = nil;
        if (paired) {
            for (SCDisplay* screen in content.displays) {
                if (screen.displayID == displays[0]) selected = screen;
                if (screen.displayID == displays[1]) secondary = screen;
            }
        }
        __block bool displayHdr = false;
        const auto targetDisplay = display;
        dispatch_sync(dispatch_get_main_queue(), ^{ displayHdr = DisplaySupportsHdrOnMain(targetDisplay); });
        hostHdrEnabled = displayHdr && !screenLocked.load();
        SCContentFilter* filter = nil;
        if (selected && privacyRequested) {
            const auto pid = NSProcessInfo.processInfo.processIdentifier;
            SCRunningApplication* ownApp = nil;
            for (SCRunningApplication* app in content.applications) {
                if (app.processID == pid) { ownApp = app; break; }
            }
            if (ownApp) {
                auto* exceptions = [NSMutableArray<SCWindow*> array];
                NSSet<NSNumber*>* overlayIDs = privacyScreen.windowIDs;
                for (SCWindow* window in content.windows) {
                    if (window.owningApplication.processID == pid && ![overlayIDs containsObject:@(window.windowID)]) {
                        [exceptions addObject:window];
                    }
                }
                // Exclude this application's future windows before ordering the overlays on screen.
                filter = [[SCContentFilter alloc] initWithDisplay:selected excludingApplications:@[ownApp]
                    exceptingWindows:exceptions];
            }
            if (!filter && !privacyScreen) privacyRequested = false;
        }
        if (!selected || (privacyRequested && !filter)) return CaptureResult::Failed;
        if (!SetupEncoder()) {
            ResetEncoder();
            if (paired) {
                desktopPairRequested = false;
                return CaptureResult::Reconfigure;
            }
            return captureFailure(nil);
        }
        auto* config = [SCStreamConfiguration new];
        if (paired) {
            const auto scaled = [](int native, int canvas, int output) {
                return std::clamp(static_cast<int>((static_cast<int64_t>(native) * output) / canvas) & ~1, 2, output - 2);
            };
            desktopPairCaptureSize.width[0] = scaled(desktopPairSize.width[0], desktopPairSize.CanvasWidth(), width);
            desktopPairCaptureSize.width[1] = width - desktopPairCaptureSize.width[0];
            for (size_t i = 0; i < desktopPairSize.height.size(); ++i)
                desktopPairCaptureSize.height[i] = desktopPairSize.height[i] == desktopPairSize.CanvasHeight()
                    ? height : scaled(desktopPairSize.height[i], desktopPairSize.CanvasHeight(), height);
            NSDictionary* properties = @{
                (__bridge NSString*)kCVPixelBufferWidthKey: @(width),
                (__bridge NSString*)kCVPixelBufferHeightKey: @(height),
                (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{}
            };
            if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)properties, &desktopPairPool) != kCVReturnSuccess) {
                desktopPairRequested = false;
                ResetEncoder();
                return CaptureResult::Reconfigure;
            }
        }
        config.width = paired ? desktopPairCaptureSize.width[0] : width;
        config.height = paired ? desktopPairCaptureSize.height[0] : height;
        if (hdrActive) {
            config.pixelFormat = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            config.colorSpaceName = kCGColorSpaceITUR_2100_PQ;
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
            if (@available(macOS 15.0, *)) {
                config.captureDynamicRange = SCCaptureDynamicRangeHDRCanonicalDisplay;
            }
#endif
        } else {
            config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        }
        // [osmium-diag] capture_cfg.sh writes these; 0 or unset keeps the upstream value.
        auto* diagDefaults = [NSUserDefaults standardUserDefaults];
        const NSInteger diagInFlight = [diagDefaults integerForKey:@"osmiumDiagMaxInFlight"];
        const NSInteger diagDepth = [diagDefaults integerForKey:@"osmiumDiagQueueDepth"];
        const NSInteger diagPct = [diagDefaults integerForKey:@"osmiumDiagIntervalPct"];
        maxEncodesInFlight.store(diagInFlight > 0 ? static_cast<int>(diagInFlight) : 2);
        config.minimumFrameInterval = CMTimeMake(diagPct > 0 ? diagPct : 100, fps * 100);
        // Up to maxEncodesInFlight (2) surfaces in VideoToolbox + 1 latest in lastImage + 1 free for WindowServer.
        config.queueDepth = diagDepth > 0 ? diagDepth : maxEncodesInFlight + 2;
        NSLog(@"[osmium-diag] capture queueDepth=%ld intervalPct=%ld maxInFlight=%d fps=%d",
            static_cast<long>(config.queueDepth), static_cast<long>(diagPct > 0 ? diagPct : 100),
            maxEncodesInFlight.load(), fps);
        config.showsCursor = showCursor && !paired;
        if (!filter) filter = [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:@[]];
        auto* output = [OsmiumCaptureOutput new];
        output.host = this;
        output.desktopPairIndex = paired ? 0 : -1;
        if (@available(macOS 13.0, *)) {
            config.capturesAudio = captureAudio;
            if (captureAudio) {
                config.sampleRate = 48000;
                config.channelCount = 2;
                config.excludesCurrentProcessAudio = YES;
            }
        }
        auto* stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:output];
        dispatch_source_t frameTimer = nullptr;
        if (this->config.fixedFrameRate) {
            frameTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, samples);
            if (!frameTimer) {
                ResetEncoder();
                return CaptureResult::Failed;
            }
            const uint64_t interval = NSEC_PER_SEC / static_cast<uint64_t>(fps);
            dispatch_source_set_timer(frameTimer, dispatch_time(DISPATCH_TIME_NOW, interval),
                                      interval, interval / 10);
            dispatch_source_set_event_handler(frameTimer, ^{
                if (!output.captureError && lastImage &&
                    encodesInFlight.load(std::memory_order_seq_cst) < maxEncodesInFlight) {
                    Encode(lastImage, pendingPts);
                }
            });
            dispatch_activate(frameTimer);
        }
        auto started = dispatch_semaphore_create(0);
        hasCaptureFrame.store(false);
        __block BOOL captureOK = NO;
        __block NSError* startError = nil;
        NSError* outputError = nil;
        if ([stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:samples error:&outputError]) {
            if (@available(macOS 13.0, *)) {
                if (captureAudio) {
                    [stream addStreamOutput:output type:SCStreamOutputTypeAudio sampleHandlerQueue:audioSamples error:nullptr];
                }
            }
            [stream startCaptureWithCompletionHandler:^(NSError* error) {
                captureOK = error == nil;
                startError = error;
                dispatch_semaphore_signal(started);
            }];
        } else {
            dispatch_semaphore_signal(started);
        }
        auto result = CaptureResult::Ended;
        bool startCompleted = wait(started);
        SCStream* secondaryStream = nil;
        OsmiumCaptureOutput* secondaryOutput = nil;
        if (paired && startCompleted && captureOK && !Stopping() && secondary) {
            auto* secondaryConfig = [SCStreamConfiguration new];
            secondaryConfig.width = desktopPairCaptureSize.width[1];
            secondaryConfig.height = desktopPairCaptureSize.height[1];
            secondaryConfig.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            secondaryConfig.minimumFrameInterval = CMTimeMake(1, fps);
            secondaryConfig.queueDepth = maxEncodesInFlight + 2;
            secondaryConfig.showsCursor = NO;
            secondaryOutput = [OsmiumCaptureOutput new];
            secondaryOutput.host = this;
            secondaryOutput.desktopPairIndex = 1;
            auto* secondaryFilter = [[SCContentFilter alloc] initWithDisplay:secondary excludingWindows:@[]];
            secondaryStream = [[SCStream alloc] initWithFilter:secondaryFilter configuration:secondaryConfig delegate:secondaryOutput];
            captureOK = NO;
            if ([secondaryStream addStreamOutput:secondaryOutput type:SCStreamOutputTypeScreen sampleHandlerQueue:samples error:&outputError]) {
                auto secondaryReady = dispatch_semaphore_create(0);
                [secondaryStream startCaptureWithCompletionHandler:^(NSError* error) {
                    captureOK = error == nil;
                    startError = error;
                    dispatch_semaphore_signal(secondaryReady);
                }];
                startCompleted = wait(secondaryReady);
            }
        } else if (paired) {
            captureOK = NO;
        }
        if (startCompleted && captureOK && !Stopping()) {
            if (privacyRequested && !privacyScreen && !ShowPrivacyScreen()) {
                privacyRequested = false;
                reconfigure = true;
            }
            const auto startedAt = MobileTransport::NowMillis();
            auto lastRx = startedAt;
            auto nextStatus = lastRx;
            std::vector<uint8_t> packet;
            while (!Stopping() && !reconfigure) {
                @autoreleasepool {
                    if (NSError* error = output.captureError ?: secondaryOutput.captureError) {
                        if (paired) desktopPairRequested = false;
                        result = paired ? CaptureResult::Reconfigure : captureFailure(error);
                        break;
                    }
                    const int received = transport.ReceiveEncrypted(packet, 25);
                    const auto now = MobileTransport::NowMillis();
                    if (Stopping() || received < 0 || now - lastRx >= (OnRelay() ? 35000 : 15000)) break;
                    if (received > 0) {
                        lastRx = now;
                        Process(packet);
                    }
                    if (hasCaptureFrame.load()) {
                        recoveryDeadline = 0;
                    } else if (paired && now - startedAt >= 3000) {
                        desktopPairRequested = false;
                        result = CaptureResult::Reconfigure;
                        break;
                    } else if (!isExtendedDisplay && now - startedAt >= 1500 &&
                               (recoveryDeadline != 0 || screenLocked.load() || DisplayUnavailable(display))) {
                        result = CaptureResult::Interrupted;
                        break;
                    }
                    if (OnRelay() != encoderUsesRelay) {
                        reconfigure = true;
                        break;
                    }
                    // Rebuild without low-latency rate control if the encoder keeps dropping frames.
                    if (hdrCaptureMismatch.load(std::memory_order_relaxed) ||
                        ((lowLatencyActive || hdrActive) && emptyOutputs.load(std::memory_order_relaxed) >= 8)) {
                        if (!hdrCaptureMismatch.load(std::memory_order_relaxed) && lowLatencyActive)
                            lowLatencyFallback = true;
                        else
                            hdrFallback = true;
                        reconfigure = true;
                        break;
                    }
                    if (auto* audio = audioTransport.load()) {
                        for (int i = 0; i < 8; ++i) {
                            if (audio->ReceiveEncrypted(packet, 0) != 1) break;
                            ProcessAudio(*audio, packet);
                        }
                    }
                    if (trackTextFocus && now - lastFocusCheck >= 300) {
                        lastFocusCheck = now;
                        SendTextFocus();
                    }
                    if (now - lastCursorCheck >= 50) {
                        lastCursorCheck = now;
                        if (!cursorShape->inFlight.exchange(true)) {
                            const auto state = cursorShape;
                            dispatch_async(dispatch_get_main_queue(), ^{
                                state->shapeId.store(QueryMacStandardCursorIdOnMain());
                                state->inFlight.store(false);
                            });
                        }
                        const uint16_t shapeId = cursorShape->shapeId.load();
                        if (shapeId != lastSentCursorShape) {
                            lastSentCursorShape = shapeId;
                            proto::HostCursorShapePayload cs{};
                            cs.shapeId = shapeId;
                            transport.SendEncrypted(Type::HostCursorShape, &cs, sizeof(cs));
                        }
                    }
                    if (now - lastLockCheck >= 500) {
                        lastLockCheck = now;
                        const bool locked = ScreenIsLocked();
                        if (locked != screenLocked.exchange(locked)) {
                            SendStatus();
                            if (!isExtendedDisplay) {
                                result = locked ? CaptureResult::Interrupted : CaptureResult::Reconfigure;
                                break;
                            }
                        }
                    }
                    if (!reconfigure && now >= nextStatus) {
                        if (paired && (DisplayUnavailable(displays[0]) || DisplayUnavailable(displays[1]))) {
                            desktopPairRequested = false;
                            result = CaptureResult::Reconfigure;
                            break;
                        }
                        if (paired && ReadDesktopPairSize(displays) != desktopPairSize) {
                            result = CaptureResult::Reconfigure;
                            break;
                        }
                        if (!HasCapturePermission()) {
                            result = CaptureResult::Failed;
                            break;
                        }
                        SendStatus();
                        nextStatus = now + 2000;
                    }
                }
            }
            if (!Stopping() && reconfigure && result == CaptureResult::Ended) result = CaptureResult::Reconfigure;
        } else if (!Stopping()) {
            NSError* error = startCompleted && startError ? startError : outputError;
            if (!error) error = output.captureError;
            result = captureFailure(error);
            if (paired && !Stopping()) {
                desktopPairRequested = false;
                result = CaptureResult::Reconfigure;
            }
            const bool accessDenied = [error.domain isEqualToString:SCStreamErrorDomain] &&
                (error.code == SCStreamErrorUserDeclined || error.code == SCStreamErrorMissingEntitlements);
            if (result != CaptureResult::Ended && hdrActive && !hdrFallback && !accessDenied && HasCapturePermission()) {
                hdrFallback = true;
                hdrActive = false;
                result = CaptureResult::Reconfigure;
            }
        }
        if (frameTimer) dispatch_source_cancel(frameTimer);
        @synchronized (output) { output.host = nullptr; }
        secondaryOutput.host = nullptr;
        [stream stopCaptureWithCompletionHandler:nil];
        [secondaryStream stopCaptureWithCompletionHandler:nil];
        dispatch_sync(audioSamples, ^{ audioUsed = 0; });
        ResetEncoder();
        return result;
    }
    return CaptureResult::Failed;
}

void Host::ResetEncoder() {
    dispatch_sync(samples, ^{
        encoderClosing.store(true, std::memory_order_seq_cst);
        pendingEncode.store(false, std::memory_order_seq_cst);
        hasPendingFrame = false;
        if (encoder) {
            VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid);
            VTCompressionSessionInvalidate(encoder);
            CFRelease(encoder);
            encoder = nullptr;
        }
        encodesInFlight.store(0, std::memory_order_seq_cst);
        emptyOutputs.store(0, std::memory_order_relaxed);
        hdrCaptureMismatch.store(false, std::memory_order_relaxed);
        encoderClosing.store(false, std::memory_order_seq_cst);
        if (lastImage) {
            CVPixelBufferRelease(lastImage);
            lastImage = nullptr;
        }
        for (auto& frame : desktopPairFrames) {
            if (frame) CVPixelBufferRelease(frame);
            frame = nullptr;
        }
        if (desktopPairPool) {
            CVPixelBufferPoolRelease(desktopPairPool);
            desktopPairPool = nullptr;
        }
        lastDesktopPairFrameUs = 0;
        lastPts = kCMTimeInvalid;
        pendingPts = kCMTimeInvalid;
        forceKey.store(true);
    });
}

int Host::VideoBitrateLimit(int requested, bool relay) const {
    const int supported = relay ? 8000 : 500000;
    const int ceiling = config.maxBitrate > 0 ? std::clamp(config.maxBitrate, 500, supported) : supported;
    return std::clamp(requested > 0 ? requested : 6000, 500, ceiling);
}

void Host::ResetBitratePath(int route, uint64_t now) {
    routeAtEncode = route;
    lastBitrateChange = now;
    lastAppliedFeedbackMs = lastPeerFeedbackMs.load();
    lastTrafficMs = now;
    sentVideoBytes.exchange(0);
    lastVideoSendFailureMs.store(0);
    pathBaselineRttMs = 0;
    bitrateProbe.Reset(now);
}

bool Host::SetupEncoder() {
    auto displayMode = ReadDisplayMode(display);
    const bool paired = desktopPairActive.load();
    if (paired) {
        displayMode.width = desktopPairSize.CanvasWidth();
        displayMode.height = desktopPairSize.CanvasHeight();
    }
    if (displayMode.width <= 1 || displayMode.height <= 1) return false;
    const auto cap = [](int setting, int minimum, int maximum) {
        return setting > 0 ? std::clamp(setting, minimum, maximum) : maximum;
    };
    const int route = transport.GetRoute();
    const bool relay = route == static_cast<int>(TransportRoute::CloudRelay);
    encoderUsesRelay = relay;
    int targetFps = cap(profile.desiredFps > 0 ? profile.desiredFps : 60, 10,
        cap(config.maxFps, 10, relay ? 60 : video::kMaxStreamFps));
    if (displayMode.refreshRate >= 24.0 && displayMode.refreshRate < targetFps) {
        targetFps = static_cast<int>(std::lround(displayMode.refreshRate));
    }
    const auto nonzeroMinimum = [](int requested, int minimum) {
        return requested > 0 ? std::max(requested, minimum) : 0;
    };
    auto mode = video::FitVideoMode({displayMode.width, displayMode.height, targetFps},
        relay ? 1920 : video::kMaxStreamWidth, relay ? 1080 : video::kMaxStreamHeight);
    mode = video::FitVideoMode(mode, nonzeroMinimum(config.maxWidth, 320), nonzeroMinimum(config.maxHeight, 240));
    mode = video::FitVideoMode(mode, nonzeroMinimum(profile.desiredWidth * (paired ? 2 : 1), 320),
        nonzeroMinimum(profile.desiredHeight, 240));
    const int ceiling = VideoBitrateLimit(profile.desiredBitrateKbps, relay);
    bitrate.store(ceiling);
    updatedBitrateLimit.store(0);
    NSMutableDictionary* specification = [NSMutableDictionary dictionary];
    if (config.encoder == 1) {
        specification[(__bridge NSString*)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;
    } else if (config.encoder == 2) {
        specification[(__bridge NSString*)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = @NO;
    }
    if (!pathBitrate || routeAtEncode != route) {
        const bool wanDirect = !relay && route != static_cast<int>(TransportRoute::LanIPv4);
        pathBitrate = wanDirect ? video::StartWanBitrateKbps(ceiling) : ceiling;
        ResetBitratePath(route, MobileTransport::NowMillis());
    } else {
        if (pathBitrate > ceiling) bitrateProbe.Reset(MobileTransport::NowMillis());
        pathBitrate = std::min(pathBitrate, ceiling);
    }
    const bool wantHdr = !paired && profile.enableHdr != 0 && hostHdrEnabled && !hdrFallback;
    const auto preferred = profile.codecPreference > 0 ? profile.codecPreference : config.codec;
    const auto tryCodec = [&](const video::VideoMode& candidate, CMVideoCodecType format) {
        const auto openConfigured = [&](NSDictionary* spec, bool useHdr) {
            const auto result = VTCompressionSessionCreate(nullptr, candidate.width, candidate.height, format,
                (__bridge CFDictionaryRef)spec, nullptr, nullptr,
                [](void* ctx, void* refcon, OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef sample) {
                    auto* host = static_cast<Host*>(ctx);
                    std::unique_ptr<DiagFrame> diag(static_cast<DiagFrame*>(refcon)); // [osmium-diag]
                    const uint64_t diagCallbackUs = MobileTransport::NowMicros();
                    host->encodesInFlight.fetch_sub(1, std::memory_order_seq_cst);
                    if (!host->encoderClosing.load(std::memory_order_seq_cst) &&
                        host->pendingEncode.exchange(false, std::memory_order_seq_cst)) {
                        dispatch_async(host->samples, ^{
                            if (!host->encoder || !host->hasPendingFrame || !host->lastImage || host->Stopping()) return;
                            if (host->encodesInFlight.load(std::memory_order_seq_cst) >= host->maxEncodesInFlight) {
                                host->pendingEncode.store(true, std::memory_order_seq_cst);
                                if (host->encodesInFlight.load(std::memory_order_seq_cst) >= host->maxEncodesInFlight) return;
                                host->pendingEncode.store(false, std::memory_order_seq_cst);
                            }
                            host->hasPendingFrame = false;
                            host->Encode(host->lastImage, host->pendingPts);
                        });
                    }
                    if (status == noErr && sample) {
                        host->emptyOutputs.store(0, std::memory_order_relaxed);
                        host->SendFrame(sample);
                        host->DiagFrameDone(diag.get(), diagCallbackUs, true);
                    } else {
                        host->emptyOutputs.fetch_add(1, std::memory_order_relaxed);
                        host->DiagFrameDone(diag.get(), diagCallbackUs, false);
                    }
                }, this, &encoder);
            if (result != noErr) return false;

            VTSessionSetProperty(encoder, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
            VTSessionSetProperty(encoder, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue);
            VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
            const auto rateResult = VTSessionSetProperty(encoder, kVTCompressionPropertyKey_ExpectedFrameRate,
                                                         (__bridge CFNumberRef)@(candidate.fps));
            VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(pathBitrate * 1000));
            // On direct paths, avoid periodic multi-frame-sized keyframes; recover from loss via IDR/NACK requests.
            VTSessionSetProperty(encoder, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
                                 (__bridge CFNumberRef)@(relay ? 2 : 0));
            hdrActive = useHdr &&
                VTSessionSetProperty(encoder, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main10_AutoLevel) == noErr &&
                VTSessionSetProperty(encoder, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_2020) == noErr &&
                VTSessionSetProperty(encoder, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ) == noErr &&
                VTSessionSetProperty(encoder, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_2020) == noErr;
            if ((useHdr && !hdrActive) || (rateResult != noErr && candidate.fps > 240) ||
                VTCompressionSessionPrepareToEncodeFrames(encoder) != noErr) {
                VTCompressionSessionInvalidate(encoder);
                CFRelease(encoder);
                encoder = nullptr;
                hdrActive = false;
                return false;
            }
            return true;
        };
        // Low-latency rate control removes lookahead buffering on HEVC; skip H.264 where Apple Silicon drops frames.
        const auto openCodec = [&](bool useHdr) {
            lowLatencyActive = false;
            if (!lowLatencyFallback && config.encoder != 2 && format == kCMVideoCodecType_HEVC) {
                NSMutableDictionary* lowLatencySpec = [specification mutableCopy];
                lowLatencySpec[(__bridge NSString*)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
                lowLatencyActive = openConfigured(lowLatencySpec, useHdr);
            }
            return lowLatencyActive || openConfigured(specification.count ? specification : nil, useHdr);
        };
        const bool tryHdr = wantHdr && format == kCMVideoCodecType_HEVC;
        if (!openCodec(tryHdr)) {
            if (!tryHdr || !openCodec(false)) return false;
            hdrFallback = true;
        }
        codec = format;
        return true;
    };
    if (!video::OpenVideoMode(mode, [&](const video::VideoMode& candidate) {
        const bool useHevc = wantHdr || preferred == static_cast<int>(proto::VideoCodecId::HEVC) ||
            (config.encoder != 2 &&
             (preferred == 0 || preferred == static_cast<int>(proto::VideoCodecId::AV1))) ||
            (preferred == 0 && (candidate.width > 4096 || candidate.height > 4096));
        return (useHevc && tryCodec(candidate, kCMVideoCodecType_HEVC)) ||
            tryCodec(candidate, kCMVideoCodecType_H264);
    })) return false;
    width = mode.width;
    height = mode.height;
    fps = mode.fps;
    return true;
}

bool Host::CanStreamDesktopPair() const {
    if (isExtendedDisplay || privacyRequested || screenLocked.load() || displays.size() != 2) return false;
    return desktopPairSize.width[0] >= 64 && desktopPairSize.width[1] >= 64 &&
        desktopPairSize.height[0] >= 64 && desktopPairSize.height[1] >= 64 &&
        desktopPairSize.CanvasWidth() <= video::kMaxStreamWidth &&
        desktopPairSize.CanvasHeight() <= video::kMaxStreamHeight;
}

void Host::OnSample(CMSampleBufferRef sample) {
    if (Stopping() || !CMSampleBufferIsValid(sample)) return;
    auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    uint64_t diagDisplay = 0; // [osmium-diag]
    if (attachments && CFArrayGetCount(attachments)) {
        auto* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
        auto* status = (NSNumber*)info[SCStreamFrameInfoStatus];
        diagDisplay = [(NSNumber*)info[SCStreamFrameInfoDisplayTime] unsignedLongLongValue];
        if (status && status.integerValue != SCFrameStatusComplete) {
            if (config.fixedFrameRate && status.integerValue != SCFrameStatusIdle && lastImage) {
                CVPixelBufferRelease(lastImage);
                lastImage = nullptr;
                pendingPts = kCMTimeInvalid;
                forceKey.store(true);
            }
            return;
        }
    }
    auto image = CMSampleBufferGetImageBuffer(sample);
    if (!image) return;
    if (hdrActive) {
        const auto transfer = CVBufferCopyAttachment(image, kCVImageBufferTransferFunctionKey, nullptr);
        const bool isPq = !transfer || CFEqual(transfer, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ);
        if (transfer) CFRelease(transfer);
        if (!isPq || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
            hdrCaptureMismatch.store(true, std::memory_order_relaxed);
            return;
        }
    }
    // [osmium-diag] display -> delivered to the host, measured on the SCK display clock.
    diagCap.fetch_add(1);
    if (diagDisplay) {
        const int64_t lag = DiagMachUs(mach_absolute_time()) - DiagMachUs(diagDisplay);
        diagCapLagSum.fetch_add(lag);
        DiagMax(diagCapLagMax, lag);
    }
    diagDisplayMach = diagDisplay;
    diagDeliverMach = mach_absolute_time();
    AcceptVideoFrame(image, CMSampleBufferGetPresentationTimeStamp(sample));
}

void Host::OnDesktopPairSample(CMSampleBufferRef sample, int index) {
    if (Stopping() || !CMSampleBufferIsValid(sample) || !desktopPairPool) return;
    auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments && CFArrayGetCount(attachments)) {
        auto* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
        auto* status = (NSNumber*)info[SCStreamFrameInfoStatus];
        if (status && status.integerValue != SCFrameStatusComplete) return;
    }
    auto image = CMSampleBufferGetImageBuffer(sample);
    if (!image || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        CVPixelBufferGetWidth(image) != static_cast<size_t>(desktopPairCaptureSize.width[index]) ||
        CVPixelBufferGetHeight(image) != static_cast<size_t>(desktopPairCaptureSize.height[index])) return;
    CVPixelBufferRetain(image);
    if (desktopPairFrames[index]) CVPixelBufferRelease(desktopPairFrames[index]);
    desktopPairFrames[index] = image;
    if (!desktopPairFrames[0] || !desktopPairFrames[1]) return;

    const uint64_t now = MobileTransport::NowMicros();
    if (lastDesktopPairFrameUs != 0 && now - lastDesktopPairFrameUs + 500 < 1'000'000ULL / fps) return;
    NSDictionary* poolOptions = @{(__bridge NSString*)kCVPixelBufferPoolAllocationThresholdKey: @(maxEncodesInFlight + 3)};
    CVPixelBufferRef composite = nullptr;
    if (CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(nullptr, desktopPairPool,
        (__bridge CFDictionaryRef)poolOptions, &composite) != kCVReturnSuccess) return;
    if (CVPixelBufferLockBaseAddress(composite, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(composite);
        return;
    }
    for (size_t plane = 0; plane < 2; ++plane) {
        const auto stride = CVPixelBufferGetBytesPerRowOfPlane(composite, plane);
        std::memset(CVPixelBufferGetBaseAddressOfPlane(composite, plane), plane == 0 ? 16 : 128,
            stride * CVPixelBufferGetHeightOfPlane(composite, plane));
    }
    bool copied = true;
    size_t offset = 0;
    for (size_t i = 0; i < desktopPairFrames.size(); ++i) {
        auto source = desktopPairFrames[i];
        if (CVPixelBufferLockBaseAddress(source, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            copied = false;
            break;
        }
        for (size_t plane = 0; plane < 2; ++plane) {
            const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(source, plane));
            auto* target = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(composite, plane));
            const size_t sourceStride = CVPixelBufferGetBytesPerRowOfPlane(source, plane);
            const size_t targetStride = CVPixelBufferGetBytesPerRowOfPlane(composite, plane);
            for (size_t row = 0; row < CVPixelBufferGetHeightOfPlane(source, plane); ++row)
                std::memcpy(target + row * targetStride + offset, pixels + row * sourceStride, desktopPairCaptureSize.width[i]);
        }
        CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
        offset += desktopPairCaptureSize.width[i];
    }
    CVPixelBufferUnlockBaseAddress(composite, 0);
    if (copied) {
        lastDesktopPairFrameUs = now;
        AcceptVideoFrame(composite, CMSampleBufferGetPresentationTimeStamp(sample));
    }
    CVPixelBufferRelease(composite);
}

void Host::AcceptVideoFrame(CVPixelBufferRef image, CMTime pts) {
    hasCaptureFrame.store(true);
    CVPixelBufferRetain(image);
    if (lastImage) CVPixelBufferRelease(lastImage);
    lastImage = image;
    if (config.fixedFrameRate) {
        pendingPts = pts;
        return;
    }
    // Keep at most maxEncodesInFlight frames inside VideoToolbox; coalesce newer captures into lastImage.
    if (encodesInFlight.load(std::memory_order_seq_cst) >= maxEncodesInFlight &&
        !forceKey.load(std::memory_order_relaxed)) {
        if (hasPendingFrame) diagDrop.fetch_add(1); // [osmium-diag] an unencoded capture was replaced
        hasPendingFrame = true;
        pendingPts = pts;
        pendingEncode.store(true, std::memory_order_seq_cst);
        if (encodesInFlight.load(std::memory_order_seq_cst) >= maxEncodesInFlight) return;
    }
    hasPendingFrame = false;
    pendingEncode.store(false, std::memory_order_seq_cst);
    Encode(image, pts);
}

void Host::OnAudioSample(CMSampleBufferRef sample) {
    auto* audio = audioTransport.load();
    auto* channel = (audio && audio->IsConnected()) ? audio : &transport;
    if (!channel->IsConnected() || Stopping() || audioMuted.load() || !CMSampleBufferIsValid(sample)) {
        audioUsed = 0;
        audioStreamStart = true;
        return;
    }
    const auto format = CMSampleBufferGetFormatDescription(sample);
    const auto* pcm = format ? CMAudioFormatDescriptionGetStreamBasicDescription(format) : nullptr;
    if (!pcm || pcm->mFormatID != kAudioFormatLinearPCM || pcm->mSampleRate != 48000 ||
        pcm->mChannelsPerFrame != 2 || pcm->mBitsPerChannel != 32 ||
        !(pcm->mFormatFlags & kAudioFormatFlagIsFloat)) return;
    if (!audioEncoder) {
        audioEncoder = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, nullptr);
        if (!audioEncoder) return;
        opus_encoder_ctl(audioEncoder, OPUS_SET_COMPLEXITY(5));
    }
    alignas(AudioBufferList) std::array<uint8_t, sizeof(AudioBufferList) + sizeof(AudioBuffer)> storage{};
    auto* list = reinterpret_cast<AudioBufferList*>(storage.data());
    CMBlockBufferRef block = nullptr;
    const auto error = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sample, nullptr, list, storage.size(), nullptr, nullptr,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block);
    if (error == noErr && list->mNumberBuffers > 0 && list->mNumberBuffers <= 2) {
        // Use the AudioBufferList tail, which CoreAudio allocates according to the channel count.
        const auto* buffers = reinterpret_cast<const AudioBuffer*>(storage.data() + offsetof(AudioBufferList, mBuffers));
        const bool planar = list->mNumberBuffers == 2;
        const auto* left = static_cast<const float*>(buffers[0].mData);
        const auto* right = planar ? static_cast<const float*>(buffers[1].mData) : left;
        auto count = std::min<CMItemCount>(CMSampleBufferGetNumSamples(sample),
            buffers[0].mDataByteSize / (sizeof(float) * (planar ? 1 : 2)));
        if (planar) count = std::min<CMItemCount>(count, buffers[1].mDataByteSize / sizeof(float));
        const auto nowUs = MobileTransport::NowMicros();
        const auto ageSec = CMTimeGetSeconds(CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()),
            CMSampleBufferGetPresentationTimeStamp(sample)));
        const auto captureAgeUs = std::isfinite(ageSec) && ageSec >= 0 && ageSec <= 5
            ? static_cast<uint64_t>(ageSec * 1'000'000) : static_cast<uint64_t>(count) * 1'000'000 / 48'000;
        const uint64_t firstCaptureUs = nowUs > captureAgeUs ? nowUs - captureAgeUs : nowUs;
        if (audioUsed && firstCaptureUs > audioCaptureUs + 60'000) {
            audioUsed = 0;
            audioStreamStart = true;
        }
        for (CMItemCount i = 0; left && right && i < count && !Stopping(); ++i) {
            if (!audioUsed) audioCaptureUs = firstCaptureUs + static_cast<uint64_t>(i) * 1'000'000 / 48'000;
            audioFrame[2 * audioUsed] = left[planar ? i : 2 * i];
            audioFrame[2 * audioUsed + 1] = right[planar ? i : 2 * i + 1];
            if (++audioUsed != audioFrameSize) continue;
            audioUsed = 0;
            std::array<uint8_t, sizeof(proto::AudioFrameHeader) + proto::kMaxAudioOpusBytes> packet{};
            auto* header = reinterpret_cast<proto::AudioFrameHeader*>(packet.data());
            const auto tuning = audioEncoding.Desired();
            osmium::audio::ConfigureOpusEncoder(audioEncoder, tuning);
            const int bytes = opus_encode_float(audioEncoder, audioFrame.data(), audioFrameSize,
                packet.data() + sizeof(*header), packet.size() - sizeof(*header));
            if (bytes <= 0) continue;
            if (audioStreamStart) audioPrevious.Reset();
            header->hdr.flags = audioStreamStart ? proto::kAudioFlagStreamStart : 0;
            audioStreamStart = false;
            header->sequence = ++audioSequence;
            header->captureTimeUs = audioCaptureUs;
            header->sampleRate = 48000;
            header->channels = 2;
            header->codecFlags = proto::kAudioCodecFlagOpusAudioMode;
            header->sampleCount = audioFrameSize;
            header->payloadBytes = static_cast<uint16_t>(bytes);
            const auto [previous, previousBytes] = audioPrevious.Data(tuning.redundancy, bytes, proto::kMaxAudioOpusBytes);
            auto* payload = packet.data() + sizeof(*header);
            if (previousBytes > 0)
            {
                header->hdr.flags |= proto::kAudioFlagHasPrevRedundant;
                header->redundantBytes = static_cast<uint16_t>(previousBytes);
                std::copy_n(previous, previousBytes, payload + bytes);
            }
            audioPrevious.Store(payload, bytes);
            channel->SendEncrypted(Type::AudioFrame, packet.data(), sizeof(*header) + bytes + previousBytes);
        }
    }
    if (block) CFRelease(block);
}

void Host::ProcessAudio(MobileTransport& channel, const std::vector<uint8_t>& packet) {
    if (packet.size() < sizeof(proto::AppPacketHeader)) return;
    const auto type = static_cast<Type>(packet[0]);
    if (type == Type::AudioPing && packet.size() == sizeof(proto::AudioPingPongPayload)) {
        auto pong = *reinterpret_cast<const proto::AudioPingPongPayload*>(packet.data());
        pong.hostTimeUs = MobileTransport::NowMicros();
        audioEncoding.Observe(pong, pong.hostTimeUs);
        channel.SendEncrypted(Type::AudioPong, &pong, sizeof(pong));
    } else if (type == Type::AudioControl && packet.size() == sizeof(proto::AudioControlPayload)) {
        const auto* control = reinterpret_cast<const proto::AudioControlPayload*>(packet.data());
        audioMuted.store(control->muted != 0);
        audioEncoding.SetRequestedQuality(control->targetBitrateKbps, control->qualityPreset);
    } else if (!viewOnly && type == Type::ClientMicAudioFrame && packet.size() >= sizeof(proto::AudioFrameHeader)) {
        const auto* header = reinterpret_cast<const proto::AudioFrameHeader*>(packet.data());
        if (header->sampleRate != 48000 || header->channels < 1 || header->channels > 2 ||
            !header->payloadBytes || header->payloadBytes > packet.size() - sizeof(*header) ||
            !header->sampleCount || header->sampleCount > 5760) return;
        micPlayback.PushOpusFrame(packet.data() + sizeof(*header), header->payloadBytes,
            header->sampleRate, header->channels, header->sampleCount, header->sequence,
            0, header->hdr.flags);
    }
}

void Host::Encode(CVPixelBufferRef image, CMTime pts) {
    if (Stopping() || !encoder) return;
    const int route = transport.GetRoute();
    const bool relay = route == static_cast<int>(TransportRoute::CloudRelay);
    if (relay != encoderUsesRelay) return; // Capture restarts with the new path's limits.
    if (!CMTIME_IS_NUMERIC(pts) || (CMTIME_IS_VALID(lastPts) && CMTimeCompare(pts, lastPts) <= 0))
        pts = CMTIME_IS_VALID(lastPts) ? CMTimeAdd(lastPts, CMTimeMake(1, fps)) : CMTimeMake(0, fps);
    lastPts = pts;
    const auto now = MobileTransport::NowMillis();
    const int limitUpdate = updatedBitrateLimit.exchange(0);
    if (limitUpdate > 0) bitrate.store(limitUpdate);
    const int ceiling = bitrate.load();
    bitrateProbe.CheckTimeout(now);
    int target = pathBitrate;
    if (target > ceiling) {
        target = ceiling;
        bitrateProbe.Reset(now);
    }
    if (route != routeAtEncode) {
        target = !relay && route != static_cast<int>(TransportRoute::LanIPv4)
            ? video::StartWanBitrateKbps(ceiling) : std::min(target, ceiling);
        ResetBitratePath(route, now);
        forceKey.store(true);
    } else if (const auto feedbackMs = lastPeerFeedbackMs.load(); feedbackMs > lastAppliedFeedbackMs &&
               now >= feedbackMs && now - feedbackMs <= 1200) {
        lastAppliedFeedbackMs = feedbackMs;
        const uint32_t rtt = lastPeerRttMs.load();
        const uint32_t loss = lastPeerLossSteps.load() * 2U;
        int trafficKbps = 0;
        if (rtt) {
            trafficKbps = static_cast<int>(sentVideoBytes.exchange(0) * 8 / std::max<uint64_t>(1, now - lastTrafficMs));
            lastTrafficMs = now;
            if (!pathBaselineRttMs || rtt < pathBaselineRttMs) pathBaselineRttMs = rtt;
        }
        const auto lastFailure = lastVideoSendFailureMs.load();
        const bool pressured = lastFailure && now >= lastFailure && now - lastFailure < 600;
        const bool delay = pathBaselineRttMs && rtt >= pathBaselineRttMs + std::max(90U, pathBaselineRttMs / 2);
        target = bitrateProbe.Observe(now, rtt, loss, trafficKbps, target, pathBitrate, ceiling, false, pressured || delay);
        if ((loss >= 50U || (delay && loss >= 10U) || (pressured && loss >= 20U)) &&
            now - lastBitrateChange >= 800) {
            target = std::min(target, std::max(500, pathBitrate * 3 / 4));
            bitrateProbe.Cut(now);
        }
    }
    if (target != pathBitrate) {
        if (VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AverageBitRate,
            (__bridge CFNumberRef)@(target * 1000)) == noErr) {
            pathBitrate = target;
            lastBitrateChange = now;
        } else {
            bitrateProbe.Cut(now);
        }
    }
    NSDictionary* options = forceKey.exchange(false) ? @{(__bridge NSString*)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
    encodesInFlight.fetch_add(1, std::memory_order_seq_cst);
    auto* diag = new DiagFrame{MobileTransport::NowMicros(), diagDisplayMach, diagDeliverMach, mach_absolute_time()}; // [osmium-diag]
    diagEnc.fetch_add(1);
    if (VTCompressionSessionEncodeFrame(encoder, image, pts, CMTimeMake(1, fps),
            (__bridge CFDictionaryRef)options, diag, nullptr) != noErr) {
        delete diag;
        encodesInFlight.fetch_sub(1, std::memory_order_seq_cst);
        if (hdrActive) {
            emptyOutputs.store(8, std::memory_order_relaxed);
        } else {
            status.store(-2);
            stop.store(true);
        }
    }
}

void Host::SendFrame(CMSampleBufferRef sample) {
    std::lock_guard lock(frameMutex);
    if (Stopping()) return;
    auto buffer = CMSampleBufferGetDataBuffer(sample);
    auto format = CMSampleBufferGetFormatDescription(sample);
    if (!buffer || !format) return;
    const size_t bytes = CMBlockBufferGetDataLength(buffer);
    if (!bytes || bytes > 4 * 1024 * 1024) return;
    auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    const bool keyframe = !attachments || CFArrayGetCount(attachments) == 0 ||
        !CFDictionaryContainsKey(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)),
            kCMSampleAttachmentKey_NotSync);
    const bool hevc = codec == kCMVideoCodecType_HEVC;
    const auto parameterSet = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex
                                   : CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
    int nalLength = 0;
    size_t setCount = 0;
    if (parameterSet(format, 0, nullptr, nullptr, &setCount, &nalLength) != noErr ||
        nalLength < 1 || nalLength > 4) return;
    std::vector<uint8_t> avcc(bytes), annexB;
    if (CMBlockBufferCopyDataBytes(buffer, 0, bytes, avcc.data()) != noErr) return;
    annexB.reserve(bytes + 256);
    const auto appendNal = [&annexB](const uint8_t* begin, size_t size) {
        annexB.insert(annexB.end(), {0, 0, 0, 1});
        annexB.insert(annexB.end(), begin, begin + size);
    };
    if (keyframe) for (size_t i = 0; i < setCount; ++i) {
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (parameterSet(format, i, &data, &size, nullptr, nullptr) != noErr || !data) return;
        appendNal(data, size);
    }
    for (size_t offset = 0; offset < bytes;) {
        if (bytes - offset < static_cast<size_t>(nalLength)) return;
        size_t size = 0;
        for (int i = 0; i < nalLength; ++i) size = (size << 8) | avcc[offset++];
        if (!size || size > bytes - offset) return;
        appendNal(avcc.data() + offset, size);
        offset += size;
    }
    const int route = transport.GetRoute();
    const bool relay = route == static_cast<int>(TransportRoute::CloudRelay);
    const bool lan = route == static_cast<int>(TransportRoute::LanIPv4);
    if (relay != encoderUsesRelay) return;
    size_t chunkSize = relay ? proto::kMaxRelayVideoChunkPayload
                             : (lan ? proto::kMaxLanVideoChunkPayload : proto::kMaxWanVideoChunkPayload);
    if (!relay && config.udpVideoMtu != 0) {
        constexpr size_t overhead = sizeof(proto::EncryptedFrameHeader) +
            std::max(sizeof(proto::VideoChunkHeader), sizeof(proto::VideoFecHeader)) + 48;
        const size_t mtu = std::clamp(config.udpVideoMtu, 1000, 1280);
        chunkSize = std::min(chunkSize, mtu - overhead);
    }
    const size_t chunks = (annexB.size() + chunkSize - 1) / chunkSize;
    // One relay frame must fit in the send queue without evicting itself.
    if (chunks > (relay ? 96 : 8192)) {
        lastVideoSendFailureMs.store(MobileTransport::NowMillis());
        forceKey.store(true);
        return;
    }
    std::vector<uint8_t> packet(sizeof(proto::VideoChunkHeader) + chunkSize);
    auto* hdr = reinterpret_cast<proto::VideoChunkHeader*>(packet.data());
    hdr->frameId = ++frame;
    hdr->totalChunks = static_cast<uint16_t>(chunks);
    hdr->codecId = static_cast<uint8_t>(hevc ? proto::VideoCodecId::HEVC : proto::VideoCodecId::H264);
    hdr->isKeyFrame = keyframe;
    hdr->width = static_cast<uint16_t>(width);
    hdr->height = static_cast<uint16_t>(height);
    hdr->colorFlags = hdrActive ? proto::kVideoFlagHdr : 0;
    if (desktopPairActive.load()) hdr->colorFlags |= proto::kVideoFlagDesktopPair;
    hdr->captureTimeUs = MobileTransport::NowMicros();
    const bool fecWanted = !relay && clientSupportsFec.load(std::memory_order_relaxed) &&
        chunks >= 1 && chunks <= 65535;
    uint32_t lossPermille = 0;
    int congLevel = 0;
    FecFramePlan fecPlan;
    std::vector<uint8_t> fecPadScratch;
    if (fecWanted) {
        lossPermille = lastPeerLossSteps.load(std::memory_order_relaxed) * 2U;
        congLevel = lossPermille >= 40 ? 2 : (lossPermille >= 15 ? 1 : 0);
        const int fecPercent = ComputeFecPercent(lan, lossPermille, keyframe, congLevel);
        const int minParity = (!lan && keyframe) ? 2
            : ((!lan && congLevel == 0 && lossPermille >= 15U) ? 2 : 1);
        const size_t shardBytes = chunks == 1 ? annexB.size() : chunkSize;
        BuildFecParity(annexB, chunks, shardBytes, fecPercent, minParity, fecPlan, fecPadScratch);
    }
    if (keyframe) {
        std::lock_guard keyLock(keyCacheMutex);
        auto& key = lastKeyCache;
        key.frameId = hdr->frameId;
        key.codecId = hdr->codecId;
        key.width = hdr->width;
        key.height = hdr->height;
        key.colorFlags = hdr->colorFlags;
        key.captureTimeUs = hdr->captureTimeUs;
        key.maxChunkPayload = chunkSize;
        key.totalChunks = static_cast<uint16_t>(chunks);
        key.totalRetransmittedChunks = 0;
        if (chunks >= 2) key.data = annexB;
        else key.data.clear();
    }
    for (size_t i = 0; i < chunks && !Stopping(); ++i) {
        if (transport.GetRoute() != route) {
            forceKey.store(true);
            return;
        }
        hdr->chunkIndex = static_cast<uint16_t>(i);
        const size_t offset = i * chunkSize;
        const size_t len = std::min(chunkSize, annexB.size() - offset);
        std::memcpy(packet.data() + sizeof(*hdr), annexB.data() + offset, len);
        if (transport.SendEncrypted(Type::VideoChunk, packet.data(), sizeof(*hdr) + len)) {
            sentVideoBytes.fetch_add(len, std::memory_order_relaxed);
        } else {
            lastVideoSendFailureMs.store(MobileTransport::NowMillis());
            if (keyframe) forceKey.store(true);
        }
        if (!relay && !lan && i % 8 == 7 && i + 1 < chunks)
            std::this_thread::sleep_for(std::chrono::microseconds(350));
    }
    if (fecWanted && fecPlan.parityTotal) {
        const size_t shardBytes = fecPlan.shardBytes;
        std::vector<uint8_t> fecPacket(sizeof(proto::VideoFecHeader) + shardBytes);
        auto* fh = reinterpret_cast<proto::VideoFecHeader*>(fecPacket.data());
        const bool paceWan = !relay && !lan;
        const uint64_t rateKbps = paceWan ? video::WanPacingRateKbps(
            std::max(500, pathBitrate > 0 ? pathBitrate : bitrate.load()), congLevel) : 0;
        video::WanPacketPacer pacer;
        size_t pi = 0;
        for (const auto& blk : fecPlan.blocks) {
            if (pi >= fecPlan.parityTotal) break;
            for (uint8_t j = 0; j < blk.parityCount; ++j, ++pi) {
                if (Stopping()) break;
                if (transport.GetRoute() != route) {
                    forceKey.store(true);
                    return;
                }
                if (paceWan) {
                    const uint64_t nowUs = MobileTransport::NowMicros();
                    const uint64_t readyUs = pacer.ReadyAt(nowUs);
                    if (readyUs > nowUs)
                        std::this_thread::sleep_for(std::chrono::microseconds(readyUs - nowUs));
                    pacer.ScheduleNext(readyUs, sizeof(proto::VideoFecHeader) + shardBytes, rateKbps);
                }
                fh->frameId = hdr->frameId;
                fh->totalChunks = hdr->totalChunks;
                fh->blockStart = blk.start;
                fh->blockDataCount = blk.dataCount;
                fh->blockParityCount = blk.parityCount;
                fh->parityIndex = j;
                fh->codecId = hdr->codecId;
                fh->isKeyFrame = hdr->isKeyFrame;
                fh->colorFlags = hdr->colorFlags;
                fh->width = hdr->width;
                fh->height = hdr->height;
                fh->shardBytes = static_cast<uint16_t>(shardBytes);
                fh->frameBytes = static_cast<uint32_t>(annexB.size());
                fh->captureTimeUs = hdr->captureTimeUs;
                std::memcpy(fecPacket.data() + sizeof(*fh), fecPlan.parity.data() + pi * shardBytes, shardBytes);
                if (transport.SendEncrypted(Type::VideoFecChunk, fecPacket.data(), sizeof(*fh) + shardBytes))
                    sentVideoBytes.fetch_add(shardBytes, std::memory_order_relaxed);
            }
        }
    }
    int32_t starting = 0;
    status.compare_exchange_strong(starting, 1);
}

void Host::SendStatus() {
    speakerMute.Refresh(CanMuteSpeaker());
    bounds = CGDisplayBounds(display);
    const auto activeMode = ReadDisplayMode(display);
    const auto primary = CGMainDisplayID();
    const bool pairAvailable = CanStreamDesktopPair();
    auto* screens = [NSMutableArray arrayWithCapacity:isExtendedDisplay ? 1 : displays.size()];
    const auto addScreen = [&](size_t index, CGDirectDisplayID id, const DisplayModeInfo& mode) {
        auto* entry = [@{@"index": @(index), @"width": @(mode.width), @"height": @(mode.height),
            @"refreshRate": @(mode.refreshRate > 0 ? std::lround(mode.refreshRate) : 60),
            @"isPrimary": @(id == primary)} mutableCopy];
        if (pairAvailable) {
            entry[@"width"] = @(desktopPairSize.width[index]);
            entry[@"height"] = @(desktopPairSize.height[index]);
            entry[@"left"] = @(index == 0 ? 0 : desktopPairSize.width[0]);
            entry[@"top"] = @0;
        }
        [screens addObject:entry];
    };
    if (isExtendedDisplay) {
        addScreen(0, display, activeMode);
    } else {
        for (size_t i = 0; i < displays.size(); ++i) {
            const auto id = displays[i];
            addScreen(i, id, id == display ? activeMode : ReadDisplayMode(id));
        }
    }
    auto* json = [NSJSONSerialization dataWithJSONObject:@{
        @"platform": @"macos", @"inputAllowed": @(!viewOnly),
        @"activeDisplayIndex": @(isExtendedDisplay ? 0 : activeDisplay),
        @"nativeWidth": @(activeMode.width), @"nativeHeight": @(activeMode.height),
        @"streamWidth": @(width), @"streamHeight": @(height), @"fps": @(fps),
        @"transportRoute": @(transport.GetRoute()),
        @"bitrateKbps": @(bitrate.load()), @"displays": screens,
        @"extendedDisplay": @(isExtendedDisplay),
        @"hostHdrEnabled": @(hostHdrEnabled), @"hdr": @(hdrActive),
        @"micPlayback": @(!viewOnly && !isExtendedDisplay && ((audioTransport.load() != nullptr) || transport.IsConnected())),
        @"speakerMuteSupported": @(!isExtendedDisplay && speakerMute.supported()),
        @"virtualSpeakerActive": @(!isExtendedDisplay && speakerMute.active()),
        @"allowPrivacyScreen": @(allowPrivacyScreen && !isExtendedDisplay),
        @"privacyScreenActive": @(privacyScreen != nil),
        @"screenLocked": @(screenLocked.load()),
        @"desktopPair": @{@"available": @(pairAvailable), @"active": @(desktopPairActive.load()),
            @"requestId": @(desktopPairRequestId)},
    } options:0 error:nullptr];
    if (!json.length) return;
    std::vector<uint8_t> packet(sizeof(proto::AppPacketHeader) + json.length);
    std::memcpy(packet.data() + sizeof(proto::AppPacketHeader), json.bytes, json.length);
    transport.SendEncrypted(Type::HostStatusJson, packet.data(), packet.size());
}

void Host::SendTextFocus() {
    auto read = [](AXUIElementRef element, CFStringRef attribute) -> CFTypeRef {
        CFTypeRef value = nullptr;
        if (element) AXUIElementCopyAttributeValue(element, attribute, &value);
        return value;
    };
    AXUIElementRef text = nullptr;
    if (trackTextFocus && AXIsProcessTrusted()) {
        auto system = AXUIElementCreateSystemWide();
        auto focused = read(system, kAXFocusedUIElementAttribute);
        if (system) CFRelease(system);
        if (focused && CFGetTypeID(focused) == AXUIElementGetTypeID()) {
            auto element = static_cast<AXUIElementRef>(focused);
            auto role = read(element, kAXRoleAttribute);
            Boolean editable = false;
            AXUIElementIsAttributeSettable(element, kAXValueAttribute, &editable);
            if (role && (CFEqual(role, kAXTextFieldRole) || CFEqual(role, kAXTextAreaRole) ||
                CFEqual(role, kAXComboBoxRole) || editable)) {
                text = static_cast<AXUIElementRef>(CFRetain(element));
            }
            if (role) CFRelease(role);
        }
        if (focused) CFRelease(focused);
    }
    if ((text == nullptr) != (focusedText == nullptr) || (text && focusedText && !CFEqual(text, focusedText))) ++focusSerial;
    if (focusedText) CFRelease(focusedText);
    focusedText = text;
    proto::HostTextFocusPayload packet{};
    packet.active = text != nullptr;
    packet.serial = focusSerial;
    if (text) bounds = CGDisplayBounds(display);
    if (text && !CGRectIsEmpty(bounds)) {
        auto position = read(text, kAXPositionAttribute);
        auto size = read(text, kAXSizeAttribute);
        CGRect rect{};
        if (position && size && CFGetTypeID(position) == AXValueGetTypeID() &&
            CFGetTypeID(size) == AXValueGetTypeID() &&
            AXValueGetValue(static_cast<AXValueRef>(position), kAXValueTypeCGPoint, &rect.origin) &&
            AXValueGetValue(static_cast<AXValueRef>(size), kAXValueTypeCGSize, &rect.size)) {
            const auto screen = CGRectIntersection(rect, bounds);
            if (!CGRectIsEmpty(screen)) {
                packet.hasRect = 1;
                packet.x = (screen.origin.x - bounds.origin.x) / bounds.size.width;
                packet.y = (screen.origin.y - bounds.origin.y) / bounds.size.height;
                packet.w = screen.size.width / bounds.size.width;
                packet.h = screen.size.height / bounds.size.height;
            }
        }
        if (position) CFRelease(position);
        if (size) CFRelease(size);
    }
    transport.SendEncrypted(Type::HostTextFocus, &packet, sizeof(packet));
}

void Host::Key(uint16_t vk, bool down, bool extended) {
    if (vk >= keys.size()) return;
    auto& held = keys[vk];
    if (down) {
        const bool repeat = held >= 0;
        if (!repeat) held = MacKey(vk, extended);
        if (held < 0) return;
        auto event = CGEventCreateKeyboardEvent(source, held, true);
        if (event && repeat) CGEventSetIntegerValueField(event, kCGKeyboardEventAutorepeat, 1);
        Post(event);
    } else if (held >= 0) {
        const int key = held;
        held = -1;
        Post(CGEventCreateKeyboardEvent(source, key, false));
    }
}

void Host::Button(size_t i, bool down, CGPoint pos) {
    if (i >= buttons.size() || buttons[i] == down) return;
    buttons[i] = down;
    const auto& m = mouse[i];
    if (down) {
        const auto now = MobileTransport::NowMillis();
        clickCount[i] = (now - lastClick[i] <= 450 && std::hypot(pos.x - clickAt[i].x, pos.y - clickAt[i].y) <= 4)
            ? std::min(clickCount[i] + 1, 3) : 1;
        lastClick[i] = now;
        clickAt[i] = pos;
    }
    auto event = CGEventCreateMouseEvent(source, down ? m.down : m.up, pos, m.button);
    if (event) CGEventSetIntegerValueField(event, kCGMouseEventClickState, clickCount[i]);
    Post(event);
}

void Host::Process(const std::vector<uint8_t>& packet) {
    if (packet.size() < sizeof(proto::AppPacketHeader)) return;
    const auto* data = packet.data();
    const auto* hdr = reinterpret_cast<const proto::AppPacketHeader*>(data);
    const auto type = static_cast<Type>(hdr->type);
    const size_t len = packet.size();
    if (type == Type::AudioPing || type == Type::AudioControl || type == Type::ClientMicAudioFrame) {
        if (!isExtendedDisplay) ProcessAudio(transport, packet);
        return;
    }
    if (type == Type::AuthRequest && len == sizeof(proto::AuthRequestPayload)) {
        auto* retry = reinterpret_cast<const proto::AuthRequestPayload*>(data);
        if (SameTag(retry->authTag, profile.authTag)) {
            clientSupportsFec.store((retry->hdr.flags & proto::kPeerCapVideoFec) != 0);
            ReplyAuth(transport, true);
        }
    } else if (type == Type::Disconnect) {
        stop.store(true);
    } else if (type == Type::Ping && len == sizeof(proto::PingPongPayload)) {
        auto pong = *reinterpret_cast<const proto::PingPongPayload*>(data);
        if ((pong.hdr.flags & proto::kPingFlagHasTelemetry) != 0) {
            lastPeerLossSteps.store((pong.hdr.flags >> 1) & 0x3FU);
            lastPeerRttMs.store(pong.hdr.reserved);
            lastPeerFeedbackMs.store(MobileTransport::NowMillis());
        }
        pong.hdr.flags = 0;
        pong.hdr.reserved = 0;
        pong.hostTimeUs = MobileTransport::NowMicros();
        transport.SendEncrypted(Type::Pong, &pong, sizeof(pong));
    } else if (type == Type::ControlDesktopPair && len == sizeof(proto::ControlDesktopPairPayload)) {
        const auto& request = *reinterpret_cast<const proto::ControlDesktopPairPayload*>(data);
        if (isExtendedDisplay || request.enabled > 1 || request.requestId == 0 ||
            static_cast<int32_t>(request.requestId - desktopPairRequestId) <= 0) return;
        desktopPairRequestId = request.requestId;
        const bool requested = request.enabled != 0 && CanStreamDesktopPair();
        if (requested != desktopPairRequested) {
            for (size_t i = 0; i < buttons.size(); ++i)
                if (buttons[i]) Button(i, false, Cursor());
            desktopPairRequested = requested;
            reconfigure = true;
        }
    } else if (type == Type::ControlSwitchDisplay && len == sizeof(proto::ControlSwitchDisplayPayload)) {
        if (isExtendedDisplay) return;
        const int index = reinterpret_cast<const proto::ControlSwitchDisplayPayload*>(data)->displayIndex;
        if (index >= 0 && static_cast<size_t>(index) < displays.size() && index != activeDisplay) {
            for (size_t i = 0; i < buttons.size(); ++i) if (buttons[i]) Button(i, false, Cursor());
            display = displays[index];
            hdrFallback = false;
            reconfigure = true;
        }
    } else if (type == Type::ControlVideoParams && len == sizeof(proto::ControlVideoParamsPayload)) {
        const auto* params = reinterpret_cast<const proto::ControlVideoParamsPayload*>(data);
        const auto w = params->targetWidth >= 0 ? params->targetWidth : profile.desiredWidth;
        const auto h = params->targetHeight >= 0 ? params->targetHeight : profile.desiredHeight;
        const auto f = params->fps > 0 ? params->fps : profile.desiredFps;
        const auto b = params->bitrateKbps > 0 ? params->bitrateKbps : profile.desiredBitrateKbps;
        const auto hdrReq = params->enableHdr != 0 ? 1 : 0;
        const bool hdrChanged = hdrReq != (profile.enableHdr != 0 ? 1 : 0);
        if (hdrChanged) hdrFallback = false;
        const bool captureChanged = w != profile.desiredWidth || h != profile.desiredHeight ||
            f != profile.desiredFps || hdrChanged;
        if (captureChanged) reconfigure = true;
        else if (b != profile.desiredBitrateKbps) updatedBitrateLimit.store(VideoBitrateLimit(b, OnRelay()));
        profile.desiredWidth = w;
        profile.desiredHeight = h;
        profile.desiredFps = f;
        profile.desiredBitrateKbps = b;
        profile.enableHdr = hdrReq;
    } else if (type == Type::ControlTextFocus && !viewOnly && len == sizeof(proto::ControlTextFocusPayload)) {
        trackTextFocus = reinterpret_cast<const proto::ControlTextFocusPayload*>(data)->enabled != 0;
        lastFocusCheck = 0;
        if (!trackTextFocus) SendTextFocus();
    } else if (type == Type::ControlMouseMode && !viewOnly && len == sizeof(proto::ControlMouseModePayload)) {
        const bool visible = allowCursor && !reinterpret_cast<const proto::ControlMouseModePayload*>(data)->hideHostCursor;
        reconfigure = visible != showCursor;
        showCursor = visible;
        lastSentCursorShape = 0xFFFF;
    } else if (type == Type::AuxData && !viewOnly && len > sizeof(*hdr) && len <= sizeof(*hdr) + auxCapacity) {
        std::lock_guard lock(auxMutex);
        if (auxPackets.size() < maxQueuedAuxPackets) {
            auxPackets.emplace_back(packet.begin() + sizeof(*hdr), packet.end());
        }
    } else if (type == Type::VideoIdrRequest) {
        const uint64_t now = MobileTransport::NowMillis();
        if (now - lastKeyRequest < 300) return;
        lastKeyRequest = now;
        dispatch_async(samples, ^{
            // Recover a lost first frame even if the desktop has not changed.
            forceKey.store(true);
            if (encoder && lastImage) {
                hasPendingFrame = false;
                pendingEncode.store(false, std::memory_order_seq_cst);
                Encode(lastImage, kCMTimeInvalid);
            }
        });
    } else if (type == Type::VideoKeyChunkNack && len >= proto::kVideoKeyChunkNackHeaderSize) {
        const uint64_t now = MobileTransport::NowMillis();
        const auto* nack = reinterpret_cast<const proto::VideoKeyChunkNackPayload*>(data);
        const uint16_t count = std::min<uint16_t>(nack->missingCount, proto::kMaxNackChunksPerPacket);
        const size_t expected = proto::kVideoKeyChunkNackHeaderSize +
            static_cast<size_t>(count) * sizeof(uint16_t);
        bool cacheHit = false;
        bool capHit = false;
        auto snapshot = std::make_shared<CachedKeyFrame>();
        std::vector<uint16_t> retransmit;
        if (count > 0 && len >= expected) {
            constexpr uint32_t kMaxRetxChunksPerKeyFrame = 256;
            const uint32_t maxPerPass =
                transport.GetRoute() == static_cast<int>(TransportRoute::LanIPv4) ? 64U : 32U;
            std::lock_guard keyLock(keyCacheMutex);
            auto& key = lastKeyCache;
            if (key.frameId == nack->frameId && key.totalChunks == nack->totalChunks && !key.data.empty()) {
                cacheHit = true;
                std::vector<uint16_t> requested;
                requested.reserve(count);
                std::unordered_set<uint16_t> seen;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t ci = nack->missingIndices[i];
                    if (ci >= key.totalChunks || !seen.insert(ci).second) continue;
                    requested.push_back(ci);
                }
                const uint32_t remaining = key.totalRetransmittedChunks < kMaxRetxChunksPerKeyFrame
                    ? kMaxRetxChunksPerKeyFrame - key.totalRetransmittedChunks : 0;
                const size_t take = std::min<size_t>(requested.size(), std::min(remaining, maxPerPass));
                retransmit.assign(requested.begin(), requested.begin() + take);
                if (take < requested.size() && take >= remaining) capHit = true;
                if (!retransmit.empty()) {
                    key.totalRetransmittedChunks += static_cast<uint32_t>(retransmit.size());
                    snapshot->frameId = key.frameId;
                    snapshot->codecId = key.codecId;
                    snapshot->width = key.width;
                    snapshot->height = key.height;
                    snapshot->colorFlags = key.colorFlags;
                    snapshot->captureTimeUs = key.captureTimeUs;
                    snapshot->maxChunkPayload = key.maxChunkPayload;
                    snapshot->totalChunks = key.totalChunks;
                    snapshot->data = key.data;
                }
            }
        }
        if (!retransmit.empty()) {
            const int routeNow = transport.GetRoute();
            const bool wan = routeNow != static_cast<int>(TransportRoute::LanIPv4) &&
                routeNow != static_cast<int>(TransportRoute::CloudRelay);
            const uint32_t lossPermille = lastPeerLossSteps.load(std::memory_order_relaxed) * 2U;
            const int congLevel = lossPermille >= 40 ? 2 : (lossPermille >= 15 ? 1 : 0);
            const uint64_t rateKbps = wan ? video::WanPacingRateKbps(
                std::max(500, bitrate.load()), congLevel) : 0;
            dispatch_async(nackQueue, ^{
                if (routeNow != transport.GetRoute()) return;
                video::WanPacketPacer pacer;
                for (uint16_t ci : retransmit) {
                    if (Stopping()) break;
                    if (transport.GetRoute() != routeNow) break;
                    const size_t offset = static_cast<size_t>(ci) * snapshot->maxChunkPayload;
                    if (offset >= snapshot->data.size()) continue;
                    const size_t sliceLen = std::min(snapshot->maxChunkPayload, snapshot->data.size() - offset);
                    if (wan) {
                        const uint64_t nowUs = MobileTransport::NowMicros();
                        const uint64_t readyUs = pacer.ReadyAt(nowUs);
                        if (readyUs > nowUs)
                            std::this_thread::sleep_for(std::chrono::microseconds(readyUs - nowUs));
                        pacer.ScheduleNext(readyUs, sizeof(proto::VideoChunkHeader) + sliceLen, rateKbps);
                    }
                    std::vector<uint8_t> chunk(sizeof(proto::VideoChunkHeader) + sliceLen);
                    auto* ch = reinterpret_cast<proto::VideoChunkHeader*>(chunk.data());
                    ch->frameId = snapshot->frameId;
                    ch->chunkIndex = ci;
                    ch->totalChunks = snapshot->totalChunks;
                    ch->codecId = snapshot->codecId;
                    ch->isKeyFrame = 1;
                    ch->width = snapshot->width;
                    ch->height = snapshot->height;
                    ch->colorFlags = snapshot->colorFlags;
                    ch->captureTimeUs = snapshot->captureTimeUs;
                    std::memcpy(chunk.data() + sizeof(*ch), snapshot->data.data() + offset, sliceLen);
                    transport.SendEncrypted(Type::VideoChunk, chunk.data(), sizeof(*ch) + sliceLen);
                }
            });
        }
        if ((!cacheHit || capHit || retransmit.empty()) && now - lastKeyRequest >= 300) {
            lastKeyRequest = now;
            dispatch_async(samples, ^{
                forceKey.store(true);
                if (encoder && lastImage) {
                    hasPendingFrame = false;
                    pendingEncode.store(false, std::memory_order_seq_cst);
                    Encode(lastImage, kCMTimeInvalid);
                }
            });
        }
    }
    if (viewOnly || Stopping()) return;
    if (type == Type::ControlVirtualAudio && len == sizeof(proto::ControlVirtualAudioPayload)) {
        if (isExtendedDisplay) return;
        if (hdr->flags & proto::kAppFlagHasActionSeq) {
            if (lastVirtualAudioAction != 0 && static_cast<int16_t>(hdr->reserved - lastVirtualAudioAction) <= 0)
                return;
            lastVirtualAudioAction = hdr->reserved;
        }
        const auto* params = reinterpret_cast<const proto::ControlVirtualAudioPayload*>(data);
        speakerMute.SetRequested(params->virtualSpeakerEnabled != 0, CanMuteSpeaker());
        SendStatus();
        return;
    }
    if (type == Type::ControlSystemAction && len == sizeof(proto::ControlSystemActionPayload)) {
        if (isExtendedDisplay) return;
        const auto action = reinterpret_cast<const proto::ControlSystemActionPayload*>(data)->action;
        if (action == static_cast<int32_t>(proto::SystemActionId::EnablePrivacyScreen) && allowPrivacyScreen) {
            if (!privacyRequested) {
                privacyRequested = true;
                reconfigure = true;
            }
        } else if (action == static_cast<int32_t>(proto::SystemActionId::DisablePrivacyScreen)) {
            if (privacyRequested) {
                privacyRequested = false;
                reconfigure = true;
            }
        } else if (action == static_cast<int32_t>(proto::SystemActionId::OpenTaskManager)) {
            dispatch_async(dispatch_get_main_queue(), ^{
                NSWorkspace* workspace = [NSWorkspace sharedWorkspace];
                NSURL* app = [workspace URLForApplicationWithBundleIdentifier:@"com.apple.ActivityMonitor"];
                if (app) [workspace openApplicationAtURL:app configuration:[NSWorkspaceOpenConfiguration configuration]
                    completionHandler:nil];
            });
        } else if (action == 3) {
            dispatch_async(dispatch_get_main_queue(), ^{ PostLockScreenShortcut(); });
        }
        return;
    }
    if (type == Type::InputStateSync && len == sizeof(proto::InputStateSyncPayload)) {
        auto* sync = reinterpret_cast<const proto::InputStateSyncPayload*>(data);
        if (lastAction != 0 && static_cast<int16_t>(sync->lastActionSeq - lastAction) < 0) return;
        for (uint16_t vk = 0; vk < keys.size(); ++vk)
            if (!(sync->heldKeys[vk >> 3] & (1u << (vk & 7)))) Key(vk, false);
        for (size_t i = 0; i < buttons.size(); ++i)
            if (buttons[i] && !(sync->mouseButtons & (1u << i))) Button(i, false, Cursor());
        return;
    }
    if (type == Type::InputKey || type == Type::InputMouseButton || type == Type::InputMouseWheel ||
        type == Type::InputUnicodeText) {
        if (hdr->flags & proto::kAppFlagHasActionSeq) {
            if (lastAction != 0 && static_cast<int16_t>(hdr->reserved - lastAction) <= 0) return;
            lastAction = hdr->reserved;
        }
    }
    if (type == Type::InputKey && len == sizeof(proto::InputKeyPayload)) {
        auto* key = reinterpret_cast<const proto::InputKeyPayload*>(data);
        Key(key->vkCode, key->isDown != 0, key->isExtended != 0);
    } else if (type == Type::InputGamepad && len == sizeof(proto::InputGamepadPayload)) {
        Gamepad(*reinterpret_cast<const proto::InputGamepadPayload*>(data));
    } else if (type == Type::InputMouseMove && len == sizeof(proto::InputMouseMovePayload)) {
        auto* move = reinterpret_cast<const proto::InputMouseMovePayload*>(data);
        bounds = CGDisplayBounds(display);
        if (!std::isfinite(move->xOrDeltaX) || !std::isfinite(move->yOrDeltaY) || CGRectIsEmpty(bounds)) return;
        auto pos = Cursor();
        auto pointerBounds = bounds;
        double x = move->xOrDeltaX, y = move->yOrDeltaY;
        if (move->isAbsolute && desktopPairActive.load() && displays.size() == 2) {
            const double desktopX = std::clamp(x, 0.0, 1.0) * desktopPairSize.CanvasWidth();
            const size_t index = desktopX < desktopPairSize.width[0] ? 0 : 1;
            pointerBounds = CGDisplayBounds(displays[index]);
            if (CGRectIsEmpty(pointerBounds)) return;
            x = (desktopX - (index == 0 ? 0 : desktopPairSize.width[0])) / desktopPairSize.width[index];
            y = y * desktopPairSize.CanvasHeight() / desktopPairSize.height[index];
        }
        pos.x = move->isAbsolute ? pointerBounds.origin.x + x * pointerBounds.size.width : pos.x + x;
        pos.y = move->isAbsolute ? pointerBounds.origin.y + y * pointerBounds.size.height : pos.y + y;
        pos.x = std::clamp(pos.x, CGRectGetMinX(pointerBounds), CGRectGetMaxX(pointerBounds) - 1);
        pos.y = std::clamp(pos.y, CGRectGetMinY(pointerBounds), CGRectGetMaxY(pointerBounds) - 1);
        for (size_t i = 0; i < buttons.size(); ++i) {
            if (!buttons[i]) continue;
            Post(CGEventCreateMouseEvent(source, mouse[i].drag, pos, mouse[i].button));
            return;
        }
        Post(CGEventCreateMouseEvent(source, kCGEventMouseMoved, pos, kCGMouseButtonLeft));
    } else if (type == Type::InputMouseButton && len == sizeof(proto::InputMouseButtonPayload)) {
        auto* btn = reinterpret_cast<const proto::InputMouseButtonPayload*>(data);
        Button(static_cast<size_t>(btn->button) - 1, btn->isDown != 0, Cursor());
    } else if (type == Type::InputMouseWheel && len == sizeof(proto::InputMouseWheelPayload)) {
        auto* wheel = reinterpret_cast<const proto::InputMouseWheelPayload*>(data);
        Post(CGEventCreateScrollWheelEvent(source, kCGScrollEventUnitPixel, 2,
              static_cast<int>(wheel->deltaY) / 3, -static_cast<int>(wheel->deltaX) / 3));
    } else if (type == Type::InputUnicodeText && len <= sizeof(*hdr) + 4096) {
        NSString* text = [[NSString alloc] initWithBytes:data + sizeof(*hdr) length:len - sizeof(*hdr)
            encoding:NSUTF8StringEncoding];
        NSUInteger offset = 0;
        while (offset < text.length && !Stopping()) {
            UniChar units[20];
            NSUInteger count = std::min<NSUInteger>(std::size(units), text.length - offset);
            if (CFStringIsSurrogateHighCharacter([text characterAtIndex:offset + count - 1])) --count;
            if (!count) break;
            [text getCharacters:units range:NSMakeRange(offset, count)];
            if (auto event = CGEventCreateKeyboardEvent(source, 0, true)) {
                CGEventKeyboardSetUnicodeString(event, count, units);
                Post(event, false);
                Post(CGEventCreateKeyboardEvent(source, 0, false), false);
            }
            offset += count;
        }
    }
}
void Host::Gamepad(const proto::InputGamepadPayload& input) {
    const auto index = input.controllerIndex;
    if (index >= gamepadReports.size()) return;
    std::lock_guard lock(gamepadMutex);
    auto& pending = gamepadReports[index];
    if (!input.connected) {
        pending = {index};
        return;
    }
    constexpr uint16_t buttons[] = {0x1000, 0x2000, 0x4000, 0x8000, 0x100, 0x200, 0x20, 0x10, 0x400, 0x40, 0x80};
    uint16_t mapped = 0;
    for (size_t i = 0; i < std::size(buttons); ++i)
        if (input.buttonsMask & buttons[i]) mapped |= 1u << i;
    const int x = !!(input.buttonsMask & 8) - !!(input.buttonsMask & 4);
    const int y = !!(input.buttonsMask & 2) - !!(input.buttonsMask & 1);
    constexpr uint8_t hats[3][3] = {{7, 0, 1}, {6, 8, 2}, {5, 4, 3}};
    std::array<uint8_t, 13> report{static_cast<uint8_t>(mapped), static_cast<uint8_t>(mapped >> 8), hats[y + 1][x + 1]};
    const int16_t axes[] = {input.leftThumbX, input.leftThumbY, input.rightThumbX, input.rightThumbY};
    for (size_t i = 0; i < std::size(axes); ++i) {
        const auto value = static_cast<uint16_t>(axes[i]);
        report[3 + i * 2] = static_cast<uint8_t>(value);
        report[4 + i * 2] = static_cast<uint8_t>(value >> 8);
    }
    report[11] = input.leftTrigger;
    report[12] = input.rightTrigger;
    pending = {index};
    pending.insert(pending.end(), report.begin(), report.end());
}
int32_t StartHostInternal(void* handle, const uint8_t* tag, int32_t flags,
    int32_t timeout, void** outHost, const int32_t* settings, const char* wallpaperPath,
    bool isExtendedDisplay, CGDirectDisplayID targetDisplayId) {
    if (!handle || !tag || !outHost || !settings) return -2;
    if (isExtendedDisplay && targetDisplayId == kCGNullDirectDisplay) return -2;
    const CaptureConfig capture{settings[0], settings[1], settings[2], settings[3],
        settings[4], settings[5], settings[6], settings[7], (flags & kHostFixedFrameRateFlag) != 0};
    *outHost = nullptr;
    const bool viewOnly = (flags & 1) != 0;
    const bool showCursor = (flags & 2) == 0;
    const bool captureAudio = !isExtendedDisplay && (flags & 4) == 0;
    const bool allowPrivacy = !isExtendedDisplay && (flags & 8) != 0;
    NSString* wallpaper = allowPrivacy && wallpaperPath ? [NSString stringWithUTF8String:wallpaperPath] : nil;
    auto& transport = *static_cast<MobileTransport*>(handle);
    const auto deadline = MobileTransport::NowMillis() + std::clamp(timeout, 500, 12000);
    std::vector<uint8_t> packet;
    while (!transport.IsHostCancelled() && MobileTransport::NowMillis() < deadline) {
        const int result = transport.ReceiveEncrypted(packet, 25);
        if (result < 0) return 0;
        if (result == 0 || packet.size() != sizeof(proto::AuthRequestPayload) ||
            packet[0] != static_cast<uint8_t>(Type::AuthRequest)) continue;
        auto* req = reinterpret_cast<proto::AuthRequestPayload*>(packet.data());
        const bool matched = SameTag(tag, req->authTag);
        if (!matched) { ReplyAuth(transport, false); return -1; }
        if (transport.IsHostCancelled()) return 0;
        if (!CGPreflightScreenCaptureAccess() || (!viewOnly && !HasHostInputAccess())) return -2;
        try {
            auto host = std::make_unique<Host>(transport, viewOnly, showCursor, captureAudio, *req, capture,
                allowPrivacy, wallpaper, isExtendedDisplay, targetDisplayId);
            transport.SetPeerCaps(req->hdr.flags);
            mbedtls_platform_zeroize(req->authTag, sizeof(req->authTag));
            ReplyAuth(transport, true);
            auto* ptr = host.get();
            ptr->worker = std::thread([ptr] { ptr->Run(); });
            *outHost = host.release();
            return 1;
        } catch (...) { return -2; }
    }
    return 0;
}
} // namespace

#define EXPORT extern "C" __attribute__((visibility("default")))

EXPORT int32_t OsmiumMac_IsVirtualDisplaySupported(void) {
    if (@available(macOS 12.3, *)) {
        return (NSClassFromString(@"CGVirtualDisplay") != nil &&
                NSClassFromString(@"CGVirtualDisplayDescriptor") != nil &&
                NSClassFromString(@"CGVirtualDisplaySettings") != nil &&
                NSClassFromString(@"CGVirtualDisplayMode") != nil) ? 1 : 0;
    }
    return 0;
}

EXPORT void OsmiumMac_DestroyVirtualDisplay(uint32_t slotId) {
    CGVirtualDisplay* removed = nil;
    {
        auto& reg = VirtualDisplays();
        std::lock_guard lock(reg.mutex);
        auto it = reg.slots.find(slotId);
        if (it != reg.slots.end()) {
            removed = it->second;
            if (removed && removed.displayID != kCGNullDirectDisplay) {
                reg.displayIds.erase(removed.displayID);
            }
            reg.slots.erase(it);
        }
    }
    removed = nil;
}

EXPORT void OsmiumMac_DestroyAllVirtualDisplays(void) {
    std::unordered_map<uint32_t, CGVirtualDisplay*> removed;
    {
        auto& reg = VirtualDisplays();
        std::lock_guard lock(reg.mutex);
        removed.swap(reg.slots);
        reg.displayIds.clear();
    }
    removed.clear();
}

EXPORT int32_t OsmiumMac_CreateVirtualDisplay(
    uint32_t slotId,
    int32_t width,
    int32_t height,
    int32_t refreshHz,
    int32_t physicalWidthMm,
    int32_t physicalHeightMm,
    uint32_t* outDisplayId,
    int32_t* outActualWidth,
    int32_t* outActualHeight) {
    if (outDisplayId) *outDisplayId = kCGNullDirectDisplay;
    if (outActualWidth) *outActualWidth = 0;
    if (outActualHeight) *outActualHeight = 0;
    if (slotId < 1 || slotId > kMaxVirtualDisplaySlots) return 0;
    if (!OsmiumMac_IsVirtualDisplaySupported()) return 0;

    @autoreleasepool {
        const int32_t clampedW = std::clamp(width, 320, video::kMaxStreamWidth) & ~1;
        const int32_t clampedH = std::clamp(height, 320, video::kMaxStreamHeight) & ~1;
        const int32_t clampedHz = std::clamp(refreshHz, 30, video::kMaxStreamFps);

        OsmiumMac_DestroyVirtualDisplay(slotId);

        Class descClass = NSClassFromString(@"CGVirtualDisplayDescriptor");
        Class modeClass = NSClassFromString(@"CGVirtualDisplayMode");
        Class settingsClass = NSClassFromString(@"CGVirtualDisplaySettings");
        Class displayClass = NSClassFromString(@"CGVirtualDisplay");
        if (!descClass || !modeClass || !settingsClass || !displayClass) return 0;

        CGVirtualDisplayDescriptor* desc = [[descClass alloc] init];
        if (!desc) return 0;
        const std::string queueLabel = "osmium.virtualdisplay." + std::to_string(slotId);
        desc.queue = dispatch_queue_create(queueLabel.c_str(), DISPATCH_QUEUE_SERIAL);
        desc.name = [NSString stringWithFormat:@"Osmium Virtual Display %u", slotId];
        desc.maxPixelsWide = static_cast<unsigned int>(clampedW);
        desc.maxPixelsHigh = static_cast<unsigned int>(clampedH);
        const double sizeW = physicalWidthMm > 0
            ? static_cast<double>(physicalWidthMm)
            : (static_cast<double>(clampedW) / 96.0 * 25.4);
        const double sizeH = physicalHeightMm > 0
            ? static_cast<double>(physicalHeightMm)
            : (static_cast<double>(clampedH) / 96.0 * 25.4);
        desc.sizeInMillimeters = CGSizeMake(sizeW, sizeH);
        desc.vendorID = 0x4F53;
        desc.productID = 0x0001;
        desc.serialNum = slotId;
        desc.redPrimary = CGPointMake(0.64, 0.33);
        desc.greenPrimary = CGPointMake(0.30, 0.60);
        desc.bluePrimary = CGPointMake(0.15, 0.06);
        desc.whitePoint = CGPointMake(0.3127, 0.3290);
        desc.terminationHandler = ^(id, id) {};

        CGVirtualDisplay* vd = [[displayClass alloc] initWithDescriptor:desc];
        if (!vd || vd.displayID == kCGNullDirectDisplay) return 0;

        CGVirtualDisplayMode* nativeMode = [[modeClass alloc] initWithWidth:static_cast<unsigned int>(clampedW)
                                                                     height:static_cast<unsigned int>(clampedH)
                                                                refreshRate:static_cast<double>(clampedHz)];
        CGVirtualDisplaySettings* settings = [[settingsClass alloc] init];
        if (!nativeMode || !settings) return 0;

        const double ppi = physicalWidthMm > 0
            ? (static_cast<double>(clampedW) / (static_cast<double>(physicalWidthMm) / 25.4))
            : 0.0;
        const bool enableHiDpi = (ppi >= 180.0 && clampedW >= 1400 && clampedH >= 800);
        if (enableHiDpi) {
            const unsigned int logicalW = std::max<unsigned int>(320U, (static_cast<unsigned int>(clampedW) / 2U) & ~1U);
            const unsigned int logicalH = std::max<unsigned int>(320U, (static_cast<unsigned int>(clampedH) / 2U) & ~1U);
            CGVirtualDisplayMode* hiDpiMode = [[modeClass alloc] initWithWidth:logicalW
                                                                        height:logicalH
                                                                   refreshRate:static_cast<double>(clampedHz)];
            if (hiDpiMode) {
                settings.hiDPI = 1;
                settings.modes = @[hiDpiMode, nativeMode];
            } else {
                settings.hiDPI = 0;
                settings.modes = @[nativeMode];
            }
        } else {
            settings.hiDPI = 0;
            settings.modes = @[nativeMode];
        }
        if (![vd applySettings:settings]) return 0;

        const CGDirectDisplayID did = vd.displayID;
        if (did == kCGNullDirectDisplay) return 0;

        {
            auto& reg = VirtualDisplays();
            std::lock_guard lock(reg.mutex);
            reg.slots[slotId] = vd;
            reg.displayIds.insert(did);
        }

        int32_t actualW = 0;
        int32_t actualH = 0;
        if (auto modeRef = CGDisplayCopyDisplayMode(did)) {
            actualW = static_cast<int32_t>(CGDisplayModeGetPixelWidth(modeRef));
            actualH = static_cast<int32_t>(CGDisplayModeGetPixelHeight(modeRef));
            CGDisplayModeRelease(modeRef);
        }
        if (actualW <= 0) actualW = static_cast<int32_t>(CGDisplayPixelsWide(did));
        if (actualH <= 0) actualH = static_cast<int32_t>(CGDisplayPixelsHigh(did));
        if (outDisplayId) *outDisplayId = did;
        if (outActualWidth) *outActualWidth = actualW > 0 ? actualW : clampedW;
        if (outActualHeight) *outActualHeight = actualH > 0 ? actualH : clampedH;
        return 1;
    }
}

EXPORT int32_t OsmiumMac_DeriveHostMaterial(void* key, const uint8_t* peer, int32_t peerLen,
    const uint8_t* token, const uint8_t* nonce, int32_t nonceLen, const char* code,
    uint8_t* aes, uint8_t* tag) {
    return key && peerLen > 0 && nonceLen == 16 && DeriveSessionMaterial(
        *static_cast<EcdhKeyPair*>(key), peer, peerLen, token, nonce, nonceLen, code, aes, tag, true);
}

EXPORT void OsmiumMac_SetHostRole(void* transport) {
    static_cast<MobileTransport*>(transport)->SetHostRole();
}

EXPORT int32_t OsmiumMac_StartHostConfigured(void* handle, const uint8_t* tag, int32_t flags,
    int32_t timeout, void** outHost, const int32_t* settings, const char* wallpaperPath) {
    return StartHostInternal(handle, tag, flags, timeout, outHost, settings, wallpaperPath,
        false, kCGNullDirectDisplay);
}

EXPORT int32_t OsmiumMac_StartHostExtended(void* handle, const uint8_t* tag, int32_t flags,
    int32_t timeout, void** outHost, const int32_t* settings, const char* wallpaperPath,
    uint32_t targetDisplayId) {
    return StartHostInternal(handle, tag, flags, timeout, outHost, settings, wallpaperPath,
        true, static_cast<CGDirectDisplayID>(targetDisplayId));
}

EXPORT int32_t OsmiumMac_StartHost(void* handle, const uint8_t* tag, int32_t flags,
    int32_t timeout, void** outHost) {
    const int32_t defaults[8]{};
    return OsmiumMac_StartHostConfigured(handle, tag, flags, timeout, outHost, defaults, nullptr);
}

EXPORT int32_t OsmiumMac_HostStatus(void* host) { return static_cast<Host*>(host)->status.load(); }

EXPORT int32_t OsmiumMac_RequestScreenLock() {
    if ([NSThread isMainThread]) return PostLockScreenShortcut();
    __block bool requested = false;
    dispatch_sync(dispatch_get_main_queue(), ^{ requested = PostLockScreenShortcut(); });
    return requested;
}

EXPORT int32_t OsmiumMac_SendHostAux(void* handle, const uint8_t* data, int32_t len) {
    auto* host = static_cast<Host*>(handle);
    if (!host || !data || len <= 0 || static_cast<size_t>(len) > Host::auxCapacity ||
        host->viewOnly || host->Stopping()) return 0;
    std::array<uint8_t, sizeof(proto::AppPacketHeader) + Host::auxCapacity> packet{};
    std::memcpy(packet.data() + sizeof(proto::AppPacketHeader), data, len);
    return host->transport.SendEncrypted(Type::AuxData, packet.data(), sizeof(proto::AppPacketHeader) + len);
}

EXPORT int32_t OsmiumMac_PollHostAux(void* handle, uint8_t* data, int32_t capacity) {
    auto* host = static_cast<Host*>(handle);
    if (!host || !data || capacity <= 0) return 0;
    std::lock_guard lock(host->auxMutex);
    if (host->auxPackets.empty()) return 0;
    const auto& packet = host->auxPackets.front();
    const auto size = static_cast<int32_t>(packet.size());
    if (capacity < size) return 0;
    std::memcpy(data, packet.data(), size);
    host->auxPackets.pop_front();
    return size;
}

EXPORT int32_t OsmiumMac_PollHostGamepad(void* handle, uint8_t* data, int32_t capacity) {
    auto* host = static_cast<Host*>(handle);
    if (!host || !data || capacity < 14) return 0;
    std::lock_guard lock(host->gamepadMutex);
    for (auto& report : host->gamepadReports) {
        if (report.empty()) continue;
        const auto size = static_cast<int32_t>(report.size());
        std::memcpy(data, report.data(), size);
        report.clear();
        return size;
    }
    return 0;
}

EXPORT void OsmiumMac_AttachHostAudio(void* handle, void* audio) {
    static_cast<Host*>(handle)->audioTransport.store(static_cast<MobileTransport*>(audio));
}

EXPORT void OsmiumMac_CancelHostTransport(void* transport) { static_cast<MobileTransport*>(transport)->CancelHost(); }
EXPORT void OsmiumMac_StopHost(void* host) { delete static_cast<Host*>(host); }
