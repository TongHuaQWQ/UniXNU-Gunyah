// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standard Apple Virtualization.framework-style Objective-C smoke test
// executed directly through libGunyahVZ.dylib on Qualcomm SM7675 Gunyah EL2.
// Verifies VZVirtualMachine + VZLinuxBootLoader + VirtIO-blk/net/9p/vsock.
#import <Foundation/Foundation.h>
#include <string.h>
#include <unistd.h>
#import "GunyahVZ.h"

@interface GVZTestDelegate : NSObject <VZVirtualMachineDelegate, VZVirtioSocketListenerDelegate>
@property (nonatomic, strong) dispatch_semaphore_t done;
@property (nonatomic, assign) BOOL guestStopped;
@property (nonatomic, assign) BOOL vsockEchoed;
@property (nonatomic, strong) NSError *stopError;
@end

@implementation GVZTestDelegate
- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine {
    (void)virtualMachine;
    self.guestStopped = YES;
    dispatch_semaphore_signal(self.done);
}
- (void)virtualMachine:(VZVirtualMachine *)virtualMachine didStopWithError:(NSError *)error {
    (void)virtualMachine;
    self.stopError = error;
    dispatch_semaphore_signal(self.done);
}
- (BOOL)listener:(VZVirtioSocketListener *)listener
    shouldAcceptNewConnection:(VZVirtioSocketConnection *)connection
             fromSocketDevice:(VZVirtioSocketDevice *)socketDevice {
    (void)listener;
    (void)socketDevice;
    int fd = connection.fileDescriptor;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        char buf[256] = {0};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n > 0) {
            char reply[300];
            int rlen = snprintf(reply, sizeof(reply), "HOST_VSOCK_ACK:%.*s", (int)n, buf);
            if (rlen > 0) {
                (void)write(fd, reply, (size_t)rlen);
            }
            self.vsockEchoed = YES;
        }
        usleep(100000);
        [connection close];
    });
    return YES;
}
@end

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        BOOL validateOnly = NO;
        BOOL testVsock = NO;
        NSString *kernelPath = @"/Users/Shared/linux/Image-6.12-gunyah";
        NSString *diskPath = @"/Users/Shared/linux/alpine-rootfs.ext4";
        NSString *sharePath = @"/Users/Shared";
        NSUInteger cpus = 4;
        uint64_t memMB = 1024;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--validate-only") == 0) validateOnly = YES;
            else if (strcmp(argv[i], "--vsock-test") == 0) testVsock = YES;
            else if (strcmp(argv[i], "--kernel") == 0 && i + 1 < argc) kernelPath = @(argv[++i]);
            else if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc) diskPath = @(argv[++i]);
            else if (strcmp(argv[i], "--mem-mb") == 0 && i + 1 < argc) memMB = strtoull(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--cpus") == 0 && i + 1 < argc) cpus = (NSUInteger)strtoul(argv[++i], NULL, 0);
        }

        if (validateOnly) {
            VZVirtualMachineConfiguration *cfg = [[VZVirtualMachineConfiguration alloc] init];
            cfg.CPUCount = 4;
            cfg.memorySize = 1024ULL * 1024ULL * 1024ULL;
            VZLinuxBootLoader *lbl = [[VZLinuxBootLoader alloc]
                initWithKernelURL:[NSURL fileURLWithPath:@"/bin/sh"]];
            lbl.commandLine = @"console=ttyS0";
            cfg.bootLoader = lbl;
            cfg.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];
            NSError *err = nil;
            BOOL ok = [cfg validateWithError:&err];
            NSLog(@"[vz_selftest] validate-only ok=%d err=%@ minMem=%llu maxMem=%llu maxCPU=%lu",
                  ok, err,
                  (unsigned long long)[VZVirtualMachineConfiguration minimumAllowedMemorySize],
                  (unsigned long long)[VZVirtualMachineConfiguration maximumAllowedMemorySize],
                  (unsigned long)[VZVirtualMachineConfiguration maximumAllowedCPUCount]);
            return ok ? 0 : 1;
        }

        if (![VZVirtualMachine isSupported]) {
            fprintf(stderr, "vz_selftest: VZVirtualMachine.isSupported == NO (UkeGunyahService missing)\n");
            return 1;
        }

        VZVirtualMachineConfiguration *cfg = [[VZVirtualMachineConfiguration alloc] init];
        cfg.CPUCount = cpus;
        cfg.memorySize = memMB * 1024ULL * 1024ULL;

        VZLinuxBootLoader *boot = [[VZLinuxBootLoader alloc]
            initWithKernelURL:[NSURL fileURLWithPath:kernelPath]];
        if (testVsock) {
            boot.commandLine = @"earlycon=uart8250,mmio32,0x09000000 console=ttyS0,115200n8 "
                               @"root=/dev/vda rw init=/bin/sh -- -c "
                               @"\"mount -t proc p /proc; exec >/dev/kmsg 2>&1; "
                               @"mkdir -p /mnt/mac; mount -t 9p -o trans=virtio,version=9p2000.L,msize=32768 hostshare /mnt/mac 2>/dev/null || true; "
                               @"/mnt/mac/linux/vsock_ping 2 5555 PING_FROM_GUEST; "
                               @"echo VZ_GUNYAH_PASS CPUS=$(nproc); free -m | head -n 2; "
                               @"mount -o remount,ro / 2>/dev/null || true; poweroff -f\"";
        } else {
            boot.commandLine = @"earlycon=uart8250,mmio32,0x09000000 console=ttyS0,115200n8 "
                               @"root=/dev/vda rw init=/bin/sh -- -c "
                               @"\"mount -t proc p /proc; exec >/dev/kmsg 2>&1; "
                               @"echo VZ_GUNYAH_PASS CPUS=$(nproc); free -m | head -n 2; "
                               @"mount -o remount,ro / 2>/dev/null || true; poweroff -f\"";
        }
        cfg.bootLoader = boot;

        NSError *err = nil;
        VZDiskImageStorageDeviceAttachment *diskAtt =
            [[VZDiskImageStorageDeviceAttachment alloc]
                initWithURL:[NSURL fileURLWithPath:diskPath]
                   readOnly:NO
                      error:&err];
        if (!diskAtt) {
            fprintf(stderr, "vz_selftest: disk attachment failed: %s\n",
                    err.localizedDescription.UTF8String);
            return 1;
        }
        cfg.storageDevices = @[[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:diskAtt]];

        VZVirtioNetworkDeviceConfiguration *net = [[VZVirtioNetworkDeviceConfiguration alloc] init];
        net.attachment = [[VZNATNetworkDeviceAttachment alloc] init];
        cfg.networkDevices = @[net];

        VZVirtioFileSystemDeviceConfiguration *fs =
            [[VZVirtioFileSystemDeviceConfiguration alloc] initWithTag:@"hostshare"];
        VZSharedDirectory *dir = [[VZSharedDirectory alloc]
            initWithURL:[NSURL fileURLWithPath:sharePath] readOnly:NO];
        fs.share = [[VZSingleDirectoryShare alloc] initWithDirectory:dir];
        cfg.directorySharingDevices = @[fs];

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
            fprintf(stderr, "vz_selftest: validate failed: %s\n",
                    err.localizedDescription.UTF8String);
            return 1;
        }

        dispatch_queue_t q = dispatch_queue_create("org.unixnu.gunyah.vz.selftest", DISPATCH_QUEUE_SERIAL);
        VZVirtualMachine *vm = [[VZVirtualMachine alloc] initWithConfiguration:cfg queue:q];
        GVZTestDelegate *del = [[GVZTestDelegate alloc] init];
        del.done = dispatch_semaphore_create(0);
        vm.delegate = del;

        VZVirtioSocketListener *listener = [[VZVirtioSocketListener alloc] init];
        listener.delegate = del;
        if (vm.socketDevices.count > 0) {
            [(VZVirtioSocketDevice *)vm.socketDevices[0] setSocketListener:listener forPort:5555];
        }

        NSMutableData *captured = [NSMutableData data];
        NSFileHandle *readEnd = outPipe.fileHandleForReading;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            while (YES) {
                NSData *chunk = [readEnd availableData];
                if (chunk.length == 0) break;
                @synchronized (captured) { [captured appendData:chunk]; }
                fwrite(chunk.bytes, 1, chunk.length, stdout);
                fflush(stdout);
            }
        });

        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        __block NSError *startErr = nil;
        printf("[vz_selftest] Starting VZVirtualMachine (%lu vCPUs, %llu MiB, vsock=%d)...\n",
               (unsigned long)cpus, (unsigned long long)memMB, testVsock);
        fflush(stdout);
        [vm startWithCompletionHandler:^(NSError *e) {
            startErr = e;
            dispatch_semaphore_signal(started);
        }];
        dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
        if (startErr) {
            fprintf(stderr, "[vz_selftest] START FAILED: %s\n",
                    startErr.localizedDescription.UTF8String);
            return 1;
        }
        printf("[vz_selftest] VM running (state=%ld, socketDevices=%lu)\n",
               (long)vm.state, (unsigned long)vm.socketDevices.count);

        long w = dispatch_semaphore_wait(del.done, dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_SEC));
        [outPipe.fileHandleForWriting closeFile];
        usleep(150000);

        NSString *outStr = nil;
        @synchronized (captured) {
            outStr = [[NSString alloc] initWithData:captured encoding:NSUTF8StringEncoding] ?: @"";
        }
        if (w != 0) {
            fprintf(stderr, "[vz_selftest] TIMEOUT waiting for guest stop\n");
            [vm requestStopWithError:nil];
            return 1;
        }
        if (del.stopError) {
            fprintf(stderr, "[vz_selftest] STOPPED WITH ERROR: %s\n",
                    del.stopError.localizedDescription.UTF8String);
            return 1;
        }
        BOOL vsockOk = !testVsock || (del.vsockEchoed && [outStr containsString:@"HOST_VSOCK_ACK:PING_FROM_GUEST"]);
        BOOL pass = del.guestStopped && (vm.state == VZVirtualMachineStateStopped) &&
                    [outStr containsString:@"VZ_GUNYAH_PASS"] && vsockOk;
        printf("\n[vz_selftest] guestStopped=%d finalState=%ld marker=%d vsockOk=%d -> %s\n",
               del.guestStopped, (long)vm.state, [outStr containsString:@"VZ_GUNYAH_PASS"],
               vsockOk, pass ? "PASS" : "FAIL");
        return pass ? 0 : 1;
    }
}
