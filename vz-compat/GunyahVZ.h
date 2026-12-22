// SPDX-License-Identifier: BSD-2-Clause-Patent
// libGunyahVZ — Apple Virtualization.framework (Obj-C VZ*) compatibility layer
// backed in-process by Qualcomm Gunyah EL2 via UniXNU UkeGunyahService.
//
// Targets Linux guests via VZLinuxBootLoader using Gunyah Proxy-VM FDT +
// VirtIO-MMIO v2 (blk/net/9p) + 4 MiB MEM_SHARE DMA pool (restricted-dma-pool)
// + NS16550A serial console wired to VZFileHandleSerialPortAttachment.
// macOS guest boot (VZMacOSBootLoader) and pause/save/restore return
// VZErrorNotSupported on retail SM7675 Gunyah EL2 firmware.
#ifndef UNIXNU_GUNYAH_VZ_H
#define UNIXNU_GUNYAH_VZ_H

#import <Foundation/Foundation.h>
#include <net/ethernet.h>

NS_ASSUME_NONNULL_BEGIN

// ---------------------------------------------------------------------------
// Error domain & codes (matching Apple Virtualization.framework numeric ABI)
// ---------------------------------------------------------------------------
extern NSErrorDomain const VZErrorDomain;

typedef NS_ERROR_ENUM(VZErrorDomain, VZErrorCode) {
    VZErrorInternal = 1,
    VZErrorInvalidVirtualMachineConfiguration = 2,
    VZErrorInvalidVirtualMachineState = 3,
    VZErrorInvalidVirtualMachineStateTransition = 4,
    VZErrorInvalidDiskImage = 5,
    VZErrorVirtualMachineLimitExceeded = 6,
    VZErrorNetworkError = 7,
    VZErrorOutOfDiskSpace = 8,
    VZErrorOperationCancelled = 9,
    VZErrorNotSupported = 10,
    VZErrorSave = 11,
    VZErrorRestore = 12,
};

typedef NS_ENUM(NSInteger, VZVirtualMachineState) {
    VZVirtualMachineStateStopped = 0,
    VZVirtualMachineStateRunning = 1,
    VZVirtualMachineStatePaused = 2,
    VZVirtualMachineStateError = 3,
    VZVirtualMachineStateStarting = 4,
    VZVirtualMachineStatePausing = 5,
    VZVirtualMachineStateResuming = 6,
    VZVirtualMachineStateStopping = 7,
    VZVirtualMachineStateSaving = 8,
    VZVirtualMachineStateRestoring = 9,
};

typedef NS_ENUM(NSInteger, VZDiskImageCachingMode) {
    VZDiskImageCachingModeAutomatic = 0,
    VZDiskImageCachingModeUncached = 1,
    VZDiskImageCachingModeCached = 2,
};

typedef NS_ENUM(NSInteger, VZDiskImageSynchronizationMode) {
    VZDiskImageSynchronizationModeFull = 1,
    VZDiskImageSynchronizationModeFsync = 2,
    VZDiskImageSynchronizationModeNone = 3,
};

// ---------------------------------------------------------------------------
// Networking value types
// ---------------------------------------------------------------------------
@interface VZMACAddress : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithEthernetAddress:(struct ether_addr)ethernetAddress NS_DESIGNATED_INITIALIZER;
- (nullable instancetype)initWithString:(NSString *)string;
+ (instancetype)randomLocallyAdministeredAddress;
@property (readonly) struct ether_addr ethernetAddress;
@property (readonly, copy) NSString *string;
@property (readonly, getter=isBroadcastAddress) BOOL isBroadcastAddress;
@property (readonly, getter=isMulticastAddress) BOOL isMulticastAddress;
@property (readonly, getter=isUnicastAddress) BOOL isUnicastAddress;
@property (readonly, getter=isLocallyAdministeredAddress) BOOL isLocallyAdministeredAddress;
@property (readonly, getter=isUniversallyAdministeredAddress) BOOL isUniversallyAdministeredAddress;
@end

// ---------------------------------------------------------------------------
// Boot loaders
// ---------------------------------------------------------------------------
@interface VZBootLoader : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZLinuxBootLoader : VZBootLoader
- (instancetype)initWithKernelURL:(NSURL *)kernelURL NS_DESIGNATED_INITIALIZER;
@property (copy) NSURL *kernelURL;
@property (copy) NSString *commandLine;
@property (nullable, copy) NSURL *initialRamdiskURL;
@end

// ---------------------------------------------------------------------------
// Storage devices
// ---------------------------------------------------------------------------
@interface VZStorageDeviceAttachment : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZDiskImageStorageDeviceAttachment : VZStorageDeviceAttachment
- (nullable instancetype)initWithURL:(NSURL *)url
                            readOnly:(BOOL)readOnly
                               error:(NSError **)error;
- (nullable instancetype)initWithURL:(NSURL *)url
                            readOnly:(BOOL)readOnly
                         cachingMode:(VZDiskImageCachingMode)cachingMode
                 synchronizationMode:(VZDiskImageSynchronizationMode)synchronizationMode
                               error:(NSError **)error NS_DESIGNATED_INITIALIZER;
@property (readonly, copy) NSURL *URL;
@property (readonly, getter=isReadOnly) BOOL readOnly;
@property (readonly) VZDiskImageCachingMode cachingMode;
@property (readonly) VZDiskImageSynchronizationMode synchronizationMode;
@end

@interface VZStorageDeviceConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@property (readonly, strong) VZStorageDeviceAttachment *attachment;
@end

@interface VZVirtioBlockDeviceConfiguration : VZStorageDeviceConfiguration
- (instancetype)initWithAttachment:(VZStorageDeviceAttachment *)attachment NS_DESIGNATED_INITIALIZER;
+ (BOOL)validateBlockDeviceIdentifier:(NSString *)blockDeviceIdentifier error:(NSError **)error;
@property (copy) NSString *blockDeviceIdentifier;
@end

// ---------------------------------------------------------------------------
// Network devices
// ---------------------------------------------------------------------------
@interface VZNetworkDeviceAttachment : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZNATNetworkDeviceAttachment : VZNetworkDeviceAttachment
- (instancetype)init NS_DESIGNATED_INITIALIZER;
@end

@interface VZNetworkDeviceConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@property (readwrite, copy) VZMACAddress *MACAddress;
@property (readwrite, nullable, strong) VZNetworkDeviceAttachment *attachment;
@end

@interface VZVirtioNetworkDeviceConfiguration : VZNetworkDeviceConfiguration
- (instancetype)init NS_DESIGNATED_INITIALIZER;
@end

// ---------------------------------------------------------------------------
// Directory sharing (VirtIO-9P 9P2000.L backend)
// ---------------------------------------------------------------------------
@interface VZDirectoryShare : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZSharedDirectory : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithURL:(NSURL *)url readOnly:(BOOL)readOnly NS_DESIGNATED_INITIALIZER;
@property (readonly, copy) NSURL *URL;
@property (readonly, getter=isReadOnly) BOOL readOnly;
@end

@interface VZSingleDirectoryShare : VZDirectoryShare
- (instancetype)initWithDirectory:(VZSharedDirectory *)directory NS_DESIGNATED_INITIALIZER;
@property (readonly, strong) VZSharedDirectory *directory;
@end

@interface VZDirectorySharingDeviceConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZVirtioFileSystemDeviceConfiguration : VZDirectorySharingDeviceConfiguration
- (instancetype)initWithTag:(NSString *)tag NS_DESIGNATED_INITIALIZER;
+ (BOOL)validateTag:(NSString *)tag error:(NSError **)error;
@property (copy) NSString *tag;
@property (nullable, strong) VZDirectoryShare *share;
@property (class, readonly) NSString *macOSGuestAutomountTag;
@end

// ---------------------------------------------------------------------------
// Serial console ports
// ---------------------------------------------------------------------------
@interface VZSerialPortAttachment : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZFileHandleSerialPortAttachment : VZSerialPortAttachment
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithFileHandleForReading:(nullable NSFileHandle *)fileHandleForReading
                        fileHandleForWriting:(nullable NSFileHandle *)fileHandleForWriting
    NS_DESIGNATED_INITIALIZER;
@property (readonly, nullable, strong) NSFileHandle *fileHandleForReading;
@property (readonly, nullable, strong) NSFileHandle *fileHandleForWriting;
@end

@interface VZSerialPortConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@property (readwrite, nullable, strong) VZSerialPortAttachment *attachment;
@end

@interface VZVirtioConsoleDeviceSerialPortConfiguration : VZSerialPortConfiguration
- (instancetype)init NS_DESIGNATED_INITIALIZER;
@end

// ---------------------------------------------------------------------------
// Socket devices (VirtIO-VSOCK)
// ---------------------------------------------------------------------------
@class VZVirtioSocketDevice;
@class VZVirtioSocketConnection;
@class VZVirtioSocketListener;

@interface VZSocketDeviceConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZVirtioSocketDeviceConfiguration : VZSocketDeviceConfiguration
- (instancetype)init NS_DESIGNATED_INITIALIZER;
@end

@interface VZSocketDevice : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZVirtioSocketConnection : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@property (readonly) uint32_t destinationPort;
@property (readonly) uint32_t sourcePort;
@property (readonly) int fileDescriptor;
- (void)close;
@end

@protocol VZVirtioSocketListenerDelegate <NSObject>
@optional
- (BOOL)listener:(VZVirtioSocketListener *)listener
    shouldAcceptNewConnection:(VZVirtioSocketConnection *)connection
             fromSocketDevice:(VZVirtioSocketDevice *)socketDevice;
@end

@interface VZVirtioSocketListener : NSObject
@property (nullable, weak) id<VZVirtioSocketListenerDelegate> delegate;
@end

@interface VZVirtioSocketDevice : VZSocketDevice
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
- (void)setSocketListener:(VZVirtioSocketListener *)listener forPort:(uint32_t)port;
- (void)removeSocketListenerForPort:(uint32_t)port;
- (void)connectToPort:(uint32_t)port
    completionHandler:(void (^)(VZVirtioSocketConnection *_Nullable connection,
                                NSError *_Nullable error))completionHandler;
@end

// ---------------------------------------------------------------------------
// Graphics devices (VirtIO-GPU 2D)
// ---------------------------------------------------------------------------
@interface VZGraphicsDisplayConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZVirtioGraphicsScanoutConfiguration : VZGraphicsDisplayConfiguration
- (instancetype)initWithWidthInPixels:(NSInteger)widthInPixels
                       heightInPixels:(NSInteger)heightInPixels NS_DESIGNATED_INITIALIZER;
@property NSInteger widthInPixels;
@property NSInteger heightInPixels;
@end

@interface VZGraphicsDeviceConfiguration : NSObject <NSCopying>
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
@end

@interface VZVirtioGraphicsDeviceConfiguration : VZGraphicsDeviceConfiguration
- (instancetype)init NS_DESIGNATED_INITIALIZER;
@property (copy) NSArray<VZVirtioGraphicsScanoutConfiguration *> *scanouts;
@end

typedef void (^VZGunyahDisplayFlushHandler)(const uint8_t *pixels,
                                            uint32_t width,
                                            uint32_t height,
                                            uint32_t format,
                                            uint32_t x,
                                            uint32_t y,
                                            uint32_t w,
                                            uint32_t h);

// ---------------------------------------------------------------------------
// Virtual machine configuration
// ---------------------------------------------------------------------------
@interface VZVirtualMachineConfiguration : NSObject <NSCopying>
@property (nullable, strong) VZBootLoader *bootLoader;
@property (readwrite) uint64_t memorySize;
@property (readwrite) NSUInteger CPUCount;
@property (readwrite, copy) NSArray<VZDirectorySharingDeviceConfiguration *> *directorySharingDevices;
@property (readwrite, copy) NSArray<VZGraphicsDeviceConfiguration *> *graphicsDevices;
@property (readwrite, copy) NSArray<VZNetworkDeviceConfiguration *> *networkDevices;
@property (readwrite, copy) NSArray<VZSerialPortConfiguration *> *serialPorts;
@property (readwrite, copy) NSArray<VZSocketDeviceConfiguration *> *socketDevices;
@property (readwrite, copy) NSArray<VZStorageDeviceConfiguration *> *storageDevices;
@end

@interface VZVirtualMachineConfiguration (VZVirtualMachineConfigurationValidation)
- (BOOL)validateWithError:(NSError **)error;
@property (class, readonly) uint64_t minimumAllowedMemorySize;
@property (class, readonly) uint64_t maximumAllowedMemorySize;
@property (class, readonly) NSUInteger minimumAllowedCPUCount;
@property (class, readonly) NSUInteger maximumAllowedCPUCount;
@end

// ---------------------------------------------------------------------------
// Virtual machine & delegate
// ---------------------------------------------------------------------------
@class VZVirtualMachine;

@protocol VZVirtualMachineDelegate <NSObject>
@optional
- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine;
- (void)virtualMachine:(VZVirtualMachine *)virtualMachine didStopWithError:(NSError *)error;
@end

@interface VZVirtualMachine : NSObject
+ (instancetype)new NS_UNAVAILABLE;
- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithConfiguration:(VZVirtualMachineConfiguration *)configuration;
- (instancetype)initWithConfiguration:(VZVirtualMachineConfiguration *)configuration
                                queue:(dispatch_queue_t)queue NS_DESIGNATED_INITIALIZER;

@property (readonly, nonatomic) dispatch_queue_t queue;
@property (class, readonly, getter=isSupported) BOOL supported;
@property (readonly) VZVirtualMachineState state;
@property (nullable, weak) id<VZVirtualMachineDelegate> delegate;
@property (readonly) BOOL canStart;
@property (readonly) BOOL canStop;
@property (readonly) BOOL canPause;
@property (readonly) BOOL canResume;
@property (readonly) BOOL canRequestStop;
@property (readonly, copy) NSArray<VZSocketDevice *> *socketDevices;
@property (nullable, copy) VZGunyahDisplayFlushHandler gunyahDisplayFlushHandler;

- (void)startWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler;
- (void)stopWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler;
- (void)pauseWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler;
- (void)resumeWithCompletionHandler:(void (^)(NSError *_Nullable errorOrNil))completionHandler;
- (BOOL)requestStopWithError:(NSError **)error;
@end

NS_ASSUME_NONNULL_END

#endif // UNIXNU_GUNYAH_VZ_H
