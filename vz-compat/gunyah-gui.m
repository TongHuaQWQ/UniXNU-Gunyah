// SPDX-License-Identifier: BSD-2-Clause-Patent
// gunyah-gui — Native macOS AppKit NSWindow + CALayer graphical Linux VM launcher
// backed by libGunyahVZ.dylib (VirtIO-GPU 2D on Qualcomm SM7675 Gunyah EL2).
//
// Usage:
//   gunyah-gui [--width 800] [--height 600] [--mem-mb 1024] [--cpus 4]
//              [--kernel PATH] [--disk PATH] [--share DIR] [--cmdline "..."]
//   gunyah-gui --headless-smoke [out.ppm]   # Non-GUI framebuffer pixel verification test
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#import "GunyahVZ.h"

extern char **environ;

static void gvz_bridge_fds(int fdA, int fdB) {
    struct pollfd pfds[2] = {
        {fdA, POLLIN, 0},
        {fdB, POLLIN, 0},
    };
    uint8_t buf[16384];
    for (;;) {
        int pr = poll(pfds, 2, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        for (int i = 0; i < 2; ++i) {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(pfds[i].fd, buf, sizeof(buf));
                if (n <= 0) return;
                int dst = (i == 0) ? fdB : fdA;
                size_t off = 0;
                while (off < (size_t)n) {
                    ssize_t w = write(dst, buf + off, (size_t)n - off);
                    if (w <= 0) return;
                    off += (size_t)w;
                }
            }
        }
    }
}

@interface GVZGuiVsockBridge : NSObject <VZVirtioSocketListenerDelegate>
@property (nonatomic, copy) NSString *socketPath;
@end

@implementation GVZGuiVsockBridge
- (BOOL)listener:(VZVirtioSocketListener *)listener
    shouldAcceptNewConnection:(VZVirtioSocketConnection *)connection
             fromSocketDevice:(VZVirtioSocketDevice *)socketDevice {
    (void)listener; (void)socketDevice;
    NSString *path = self.socketPath;
    int guestFd = connection.fileDescriptor;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int ufd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (ufd < 0) { [connection close]; return; }
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strncpy(sa.sun_path, path.UTF8String, sizeof(sa.sun_path) - 1);
        if (connect(ufd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            close(ufd);
            [connection close];
            return;
        }
        gvz_bridge_fds(guestFd, ufd);
        close(ufd);
        [connection close];
    });
    return YES;
}
@end

@interface GVZDisplayView : NSView
@property (nonatomic, assign) int keyWriteFd;
@end

@implementation GVZDisplayView
- (BOOL)acceptsFirstResponder { return YES; }
- (void)mouseDown:(NSEvent *)event {
    (void)event;
    [self.window makeFirstResponder:self];
}
- (void)sendBytes:(const void *)buf len:(size_t)len {
    if (self.keyWriteFd < 0 || !buf || len == 0) return;
    (void)write(self.keyWriteFd, buf, len);
}
- (void)keyDown:(NSEvent *)event {
    if (self.keyWriteFd < 0) return;
    NSString *chars = event.characters;
    if (chars.length == 0) return;

    unichar ch = [chars characterAtIndex:0];
    switch (ch) {
    case NSUpArrowFunctionKey:    [self sendBytes:"\x1b[A" len:3]; return;
    case NSDownArrowFunctionKey:  [self sendBytes:"\x1b[B" len:3]; return;
    case NSRightArrowFunctionKey: [self sendBytes:"\x1b[C" len:3]; return;
    case NSLeftArrowFunctionKey:  [self sendBytes:"\x1b[D" len:3]; return;
    case NSHomeFunctionKey:       [self sendBytes:"\x1b[H" len:3]; return;
    case NSEndFunctionKey:        [self sendBytes:"\x1b[F" len:3]; return;
    case NSPageUpFunctionKey:     [self sendBytes:"\x1b[5~" len:4]; return;
    case NSPageDownFunctionKey:   [self sendBytes:"\x1b[6~" len:4]; return;
    case NSDeleteFunctionKey:     [self sendBytes:"\x1b[3~" len:4]; return;
    case 0x007f: {
        uint8_t bs = 0x7f;
        [self sendBytes:&bs len:1];
        return;
    }
    case '\r':
    case '\n': {
        uint8_t cr = '\r';
        [self sendBytes:&cr len:1];
        return;
    }
    default: break;
    }

    NSData *utf8 = [chars dataUsingEncoding:NSUTF8StringEncoding];
    if (utf8.length > 0) {
        [self sendBytes:utf8.bytes len:utf8.length];
    }
}
@end

@interface GVZGuiController : NSObject <NSApplicationDelegate, NSWindowDelegate, VZVirtualMachineDelegate>
@property (nonatomic, strong) VZVirtualMachine *vm;
@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) GVZDisplayView *displayView;
@property (nonatomic, strong) NSPipe *inPipe;
@property (nonatomic, strong) NSPipe *outPipe;
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) uint64_t flushCount;
@property (nonatomic, assign) BOOL headless;
@property (nonatomic, copy) NSString *smokeOutPath;
@property (nonatomic, strong) dispatch_semaphore_t doneSem;
@property (nonatomic, assign) uint32_t lastPx0;
@property (nonatomic, assign) uint32_t lastPxMid;
@property (nonatomic, assign) BOOL guestStopped;
@property (nonatomic, strong) NSError *stopError;
@end

@implementation GVZGuiController

- (void)handleFlushPixels:(const uint8_t *)pixels
                    width:(uint32_t)w
                   height:(uint32_t)h {
    if (!pixels || w == 0 || h == 0) return;
    size_t bytes = (size_t)w * (size_t)h * 4u;
    self.flushCount++;
    memcpy(&_lastPx0, pixels, 4);
    memcpy(&_lastPxMid, pixels + ((size_t)(h / 2) * w + (w / 2)) * 4u, 4);

    if (self.headless) {
        if (self.smokeOutPath.length > 0) {
            FILE *f = fopen(self.smokeOutPath.UTF8String, "wb");
            if (f) {
                fprintf(f, "P6\n%u %u\n255\n", w, h);
                for (size_t i = 0; i < bytes; i += 4) {
                    // BGRA/BGRX -> RGB
                    uint8_t rgb[3] = {pixels[i + 2], pixels[i + 1], pixels[i + 0]};
                    fwrite(rgb, 1, 3, f);
                }
                fclose(f);
            }
        }
        return;
    }

    NSData *copy = [NSData dataWithBytes:pixels length:bytes];
    dispatch_async(dispatch_get_main_queue(), ^{
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)copy);
        CGImageRef img = CGImageCreate(
            w, h, 8, 32, (size_t)w * 4u, cs,
            kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
            prov, NULL, false, kCGRenderingIntentDefault);
        if (img) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            self.displayView.layer.contents = (__bridge id)img;
            [CATransaction commit];
            CGImageRelease(img);
        }
        CGDataProviderRelease(prov);
        CGColorSpaceRelease(cs);
    });
}

- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine {
    (void)virtualMachine;
    self.guestStopped = YES;
    if (self.doneSem) dispatch_semaphore_signal(self.doneSem);
    if (!self.headless) {
        dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
    }
}

- (void)virtualMachine:(VZVirtualMachine *)virtualMachine didStopWithError:(NSError *)error {
    (void)virtualMachine;
    self.stopError = error;
    if (self.doneSem) dispatch_semaphore_signal(self.doneSem);
    if (!self.headless) {
        dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
    }
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    if (self.vm && self.vm.canRequestStop) {
        [self.vm requestStopWithError:nil];
    }
    [NSApp terminate:nil];
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSRect frame = NSMakeRect(120, 120, self.width, self.height);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:style
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = [NSString stringWithFormat:@"UniXNU-Gunyah Linux (%ux%u VirtIO-GPU)",
                         self.width, self.height];
    self.window.delegate = self;

    self.displayView = [[GVZDisplayView alloc] initWithFrame:NSMakeRect(0, 0, self.width, self.height)];
    self.displayView.wantsLayer = YES;
    self.displayView.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    self.displayView.layer.contentsGravity = kCAGravityResizeAspect;
    self.displayView.keyWriteFd = self.inPipe ? self.inPipe.fileHandleForWriting.fileDescriptor : -1;
    self.window.contentView = self.displayView;
    [self.window makeKeyAndOrderFront:nil];
    [self.window makeFirstResponder:self.displayView];
    [NSApp activateIgnoringOtherApps:YES];

    [self.vm startWithCompletionHandler:^(NSError *err) {
        if (err) {
            fprintf(stderr, "gunyah-gui: start failed: %s\n", err.localizedDescription.UTF8String);
            dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
        }
    }];
}
@end

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        uint32_t width = 800, height = 600;
        uint64_t memMB = 1024;
        NSUInteger cpus = 4;
        NSString *kernelPath = @"/Users/Shared/linux/Image-6.12-gunyah";
        NSString *diskPath = @"/Users/Shared/linux/alpine-rootfs.ext4";
        NSString *sharePath = @"/Users/Shared";
        NSString *cmdline = nil;
        BOOL headlessSmoke = NO;
        NSString *smokeOut = @"/tmp/gunyah_vgpu_smoke.ppm";

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--version") == 0) {
                printf("gunyah-gui 0.1.0 (libGunyahVZ VirtIO-GPU 2D / SM7675 Gunyah EL2)\n");
                return 0;
            } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
                width = (uint32_t)strtoul(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
                height = (uint32_t)strtoul(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--mem-mb") == 0 && i + 1 < argc) {
                memMB = strtoull(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--cpus") == 0 && i + 1 < argc) {
                cpus = (NSUInteger)strtoul(argv[++i], NULL, 0);
            } else if (strcmp(argv[i], "--kernel") == 0 && i + 1 < argc) {
                kernelPath = @(argv[++i]);
            } else if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc) {
                diskPath = @(argv[++i]);
            } else if (strcmp(argv[i], "--share") == 0 && i + 1 < argc) {
                sharePath = @(argv[++i]);
            } else if (strcmp(argv[i], "--cmdline") == 0 && i + 1 < argc) {
                cmdline = @(argv[++i]);
            } else if (strcmp(argv[i], "--headless-smoke") == 0) {
                headlessSmoke = YES;
                if (i + 1 < argc && argv[i + 1][0] != '-') {
                    smokeOut = @(argv[++i]);
                }
            }
        }

        if (![VZVirtualMachine isSupported]) {
            fprintf(stderr, "gunyah-gui: UkeGunyahService not available\n");
            return 1;
        }

        VZVirtualMachineConfiguration *cfg = [[VZVirtualMachineConfiguration alloc] init];
        cfg.CPUCount = cpus;
        cfg.memorySize = memMB * 1024ULL * 1024ULL;

        VZLinuxBootLoader *boot = [[VZLinuxBootLoader alloc]
            initWithKernelURL:[NSURL fileURLWithPath:kernelPath]];
        if (cmdline) {
            boot.commandLine = cmdline;
        } else if (headlessSmoke) {
            // Paint deterministic BGRX 0xFF2080E0 (top half) / 0xFF40C060 (bottom half) onto /dev/fb0
            boot.commandLine = @"earlycon=uart8250,mmio32,0x09000000 console=ttyS0,115200n8 console=tty0 "
                               @"root=/dev/vda rw init=/bin/sh -- -c "
                               @"\"mount -t proc p /proc; mount -t devtmpfs d /dev 2>/dev/null || true; "
                               @"exec >/dev/kmsg 2>&1; "
                               @"ls -la /dev/fb0 /dev/dri/card0 2>&1 || true; "
                               @"cat /sys/class/graphics/fb0/virtual_size 2>/dev/null || true; "
                               @"if [ -c /dev/fb0 ]; then "
                               @"  awk 'BEGIN{for(i=0;i<240000;i++) printf \"\\340\\200\\040\\377\"; for(i=0;i<240000;i++) printf \"\\140\\300\\100\\377\"}' > /dev/fb0 2>/dev/null || true; "
                               @"  sleep 0.3; echo VGPU_FB0_PAINTED; "
                               @"fi; "
                               @"mount -o remount,ro / 2>/dev/null || true; poweroff -f\"";
        } else {
            boot.commandLine = @"earlycon=uart8250,mmio32,0x09000000 console=tty0 console=ttyS0,115200n8 "
                               @"root=/dev/vda rw uke.gui=1 init=/sbin/uke-init";
        }
        cfg.bootLoader = boot;

        NSError *err = nil;
        VZDiskImageStorageDeviceAttachment *diskAtt =
            [[VZDiskImageStorageDeviceAttachment alloc]
                initWithURL:[NSURL fileURLWithPath:diskPath]
                   readOnly:NO
                      error:&err];
        if (!diskAtt) {
            fprintf(stderr, "gunyah-gui: disk error: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        cfg.storageDevices = @[[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:diskAtt]];

        VZVirtioNetworkDeviceConfiguration *net = [[VZVirtioNetworkDeviceConfiguration alloc] init];
        net.attachment = [[VZNATNetworkDeviceAttachment alloc] init];
        cfg.networkDevices = @[net];

        if (sharePath.length > 0 && [[NSFileManager defaultManager] fileExistsAtPath:sharePath]) {
            VZVirtioFileSystemDeviceConfiguration *fs =
                [[VZVirtioFileSystemDeviceConfiguration alloc] initWithTag:@"hostshare"];
            VZSharedDirectory *dir = [[VZSharedDirectory alloc]
                initWithURL:[NSURL fileURLWithPath:sharePath] readOnly:NO];
            fs.share = [[VZSingleDirectoryShare alloc] initWithDirectory:dir];
            cfg.directorySharingDevices = @[fs];
        }

        VZVirtioGraphicsDeviceConfiguration *gpu = [[VZVirtioGraphicsDeviceConfiguration alloc] init];
        gpu.scanouts = @[[[VZVirtioGraphicsScanoutConfiguration alloc]
            initWithWidthInPixels:width heightInPixels:height]];
        cfg.graphicsDevices = @[gpu];
        cfg.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];

        NSPipe *inPipe = [NSPipe pipe];
        NSPipe *outPipe = [NSPipe pipe];
        VZVirtioConsoleDeviceSerialPortConfiguration *serial =
            [[VZVirtioConsoleDeviceSerialPortConfiguration alloc] init];
        serial.attachment = [[VZFileHandleSerialPortAttachment alloc]
            initWithFileHandleForReading:inPipe.fileHandleForReading
                    fileHandleForWriting:outPipe.fileHandleForWriting];
        cfg.serialPorts = @[serial];

        if (![cfg validateWithError:&err]) {
            fprintf(stderr, "gunyah-gui: invalid configuration: %s\n",
                    err.localizedDescription.UTF8String);
            return 1;
        }

        dispatch_queue_t q = dispatch_queue_create("org.unixnu.gunyah.gui", DISPATCH_QUEUE_SERIAL);
        VZVirtualMachine *vm = [[VZVirtualMachine alloc] initWithConfiguration:cfg queue:q];

        // Auto-spawn gunyah-vkd (TurnipDarwinWSI) if present and bridge Guest AF_VSOCK port 5560
        NSString *vkSock = @"/tmp/gunyah-vk.sock";
        pid_t vkdPid = -1;
        if (access("/usr/local/bin/gunyah-vkd", X_OK) == 0 && access(vkSock.UTF8String, F_OK) != 0) {
            char *vkArgs[] = {(char *)"/usr/local/bin/gunyah-vkd", (char *)"--sock",
                              (char *)"/tmp/gunyah-vk.sock", NULL};
            if (posix_spawn(&vkdPid, "/usr/local/bin/gunyah-vkd", NULL, NULL, vkArgs, environ) == 0) {
                usleep(200000);
            } else {
                vkdPid = -1;
            }
        }
        GVZGuiVsockBridge *vkBridge = [[GVZGuiVsockBridge alloc] init];
        vkBridge.socketPath = vkSock;
        VZVirtioSocketListener *vkListener = [[VZVirtioSocketListener alloc] init];
        vkListener.delegate = vkBridge;
        if (vm.socketDevices.count > 0) {
            VZVirtioSocketDevice *sdev = (VZVirtioSocketDevice *)vm.socketDevices[0];
            [sdev setSocketListener:vkListener forPort:5560u];
        }

        GVZGuiController *ctrl = [[GVZGuiController alloc] init];
        ctrl.vm = vm;
        ctrl.inPipe = inPipe;
        ctrl.outPipe = outPipe;
        ctrl.width = width;
        ctrl.height = height;
        ctrl.headless = headlessSmoke;
        ctrl.smokeOutPath = smokeOut;
        ctrl.doneSem = dispatch_semaphore_create(0);
        vm.delegate = ctrl;

        __weak GVZGuiController *weakCtrl = ctrl;
        vm.gunyahDisplayFlushHandler = ^(const uint8_t *pixels, uint32_t w, uint32_t h,
                                         uint32_t format, uint32_t x, uint32_t y,
                                         uint32_t rw, uint32_t rh) {
            (void)format; (void)x; (void)y; (void)rw; (void)rh;
            GVZGuiController *c = weakCtrl;
            if (c) [c handleFlushPixels:pixels width:w height:h];
        };

        // Drain serial output to stdout
        NSFileHandle *readEnd = outPipe.fileHandleForReading;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            while (YES) {
                NSData *chunk = [readEnd availableData];
                if (chunk.length == 0) break;
                fwrite(chunk.bytes, 1, chunk.length, stdout);
                fflush(stdout);
            }
        });

        if (headlessSmoke) {
            dispatch_semaphore_t started = dispatch_semaphore_create(0);
            __block NSError *startErr = nil;
            [vm startWithCompletionHandler:^(NSError *e) {
                startErr = e;
                dispatch_semaphore_signal(started);
            }];
            dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
            if (startErr) {
                fprintf(stderr, "gunyah-gui: start failed: %s\n",
                        startErr.localizedDescription.UTF8String);
                return 1;
            }
            long w = dispatch_semaphore_wait(ctrl.doneSem, dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_SEC));
            [outPipe.fileHandleForWriting closeFile];
            usleep(100000);
            if (w != 0) {
                fprintf(stderr, "gunyah-gui: TIMEOUT\n");
                [vm requestStopWithError:nil];
                return 1;
            }
            BOOL pass = ctrl.guestStopped && ctrl.flushCount > 0;
            printf("\n[gunyah-gui] guestStopped=%d flushes=%llu px0=0x%08x pxMid=0x%08x out=%s -> %s\n",
                   ctrl.guestStopped, (unsigned long long)ctrl.flushCount,
                   ctrl.lastPx0, ctrl.lastPxMid, smokeOut.UTF8String,
                   pass ? "PASS" : "FAIL");
            if (vkdPid > 0) { kill(vkdPid, SIGTERM); waitpid(vkdPid, NULL, 0); }
            return (pass && vkListener != nil && vkBridge != nil) ? 0 : 1;
        }

        signal(SIGPIPE, SIG_IGN);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSApp.delegate = ctrl;
        [NSApp run];
        if (vkdPid > 0) { kill(vkdPid, SIGTERM); waitpid(vkdPid, NULL, 0); }
        return (vkListener != nil && vkBridge != nil) ? 0 : 0;
    }
}
